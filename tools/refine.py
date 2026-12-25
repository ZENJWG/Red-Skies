"""Local asset builder. Run with the game directory as working directory."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import queue
import zipfile

TOOLS = Path(__file__).resolve().parent


def status(message):
    print(message, flush=True)
    Path('refine.tmp').write_text(message, encoding='utf8')
    try:
        os.replace('refine.tmp', 'refine.status')
    except PermissionError:
        pass  # A concurrent menu read may briefly hold the status file open.


def bundles(game, dest, aircraft_only=False):
    if game.suffix.lower() == '.xbe':
        game = game.parent
    if game.is_dir():
        return game
    from extract_xiso import find_partition, walk
    dest.mkdir()
    with game.open('rb') as f:
        base = find_partition(f)
        f.seek(base + 0x10000 + 0x14)
        entries = []
        walk(f, base, *struct.unpack('<II', f.read(8)), '', entries)
        for name, offset, size in entries:
            if offset is None or Path(name).name != name:
                continue
            if name.lower() == 'airplanes.zip' or (not aircraft_only and name.lower().endswith('.bin')):
                f.seek(offset)
                data = f.read(size)
                if len(data) != size:
                    raise ValueError('Incomplete disc read')
                (dest / name).write_bytes(data)
    return dest


def meshes(args, work, output):
    from build_model_details import read_pack
    assets = bundles(args.game, work / 'assets')
    cache, _ = source_images(args.game, assets, work)
    for script, folder in [('rock_pack', 'RockFormations'), ('model_details', 'ModelDetails'),
                           ('native_lod_aliases', None)]:
        status('Building ' + script.replace('_', ' '))
        options = ['--output', output / folder, '--quality', str(args.quality)] if folder else ['--replacement', output]
        if folder:
            options += ['--textures', cache]
        subprocess.run([sys.executable, '-B', TOOLS / ('build_' + script + '.py'),
                        '--assets', assets, *options], check=True, stdout=sys.stdout, stderr=sys.stderr)
    # Keep terrain and models together in a single lazy-loaded index.
    from validate_mesh_packs import validate
    status('Checking mesh indices and geometry')
    validate(output)
    items = read_pack(output / 'ModelDetails/ModelDetails.rsp')
    for file in output.rglob('*.rsm'):
        items[file.stem.lower()] = file.read_bytes()
    if not 0 < len(items) <= 65536:
        raise ValueError('Invalid mesh count')
    with (output / 'local.rsp').open('wb') as f:
        f.write(struct.pack('<4sI', b'RSP1', len(items)))
        pos = 8 + 20 * len(items)
        for name, data in items.items():
            count, key = name.split('_')
            f.write(struct.pack('<QIII', int(key, 16), int(count), pos, len(data)))
            pos += len(data)
        for data in items.values():
            f.write(data)
    read_pack(output / 'local.rsp')
    shutil.copyfile(output / 'ModelDetails/OriginalModels.csv', output / 'OriginalModels.csv')
    for folder in ['RockFormations', 'ModelDetails']:
        shutil.copyfile(output / folder / 'models.csv', output / (folder + '.csv'))
        shutil.rmtree(output / folder)


def model(path):
    """The image model as run(batch NCHW float32 0..1) -> NCHW at its scale, on the graphics card when there is one:
    PyTorch with CUDA (half precision where the model allows it), ONNX through DirectML. run.tile: the tile size it
    works in, 0 for whole images; infer() makes it smaller when the card runs out of memory."""
    import numpy as np
    if path.suffix.lower() == '.onnx':
        import onnxruntime as ort
        options = ort.SessionOptions()
        options.intra_op_num_threads = max(1, (os.cpu_count() or 2) - 1)
        providers = ['CPUExecutionProvider']
        if 'DmlExecutionProvider' in ort.get_available_providers():
            options.enable_mem_pattern = False  # DirectML wants these two off
            options.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
            providers.insert(0, 'DmlExecutionProvider')
        session = ort.InferenceSession(str(path), options, providers=providers)
        inp, = session.get_inputs()
        dtype = {'tensor(float)': np.float32, 'tensor(float16)': np.float16}[inp.type]
        def run(x):
            return session.run(None, {inp.name: x.astype(dtype)})[0].astype(np.float32)
        gpu = session.get_providers()[0] == 'DmlExecutionProvider'
        run.device = 'DirectML' if gpu else 'CPU'
        run.tile = 0 if gpu else 192
        run.multiple = 8
        print(f'{path.name}: ONNX Runtime {ort.__version__}, {run.device}', flush=True)
        return run
    import cuda_dlls  # noqa: F401  (the CUDA libraries on the DLL path first)
    import torch
    from spandrel import ModelLoader, ImageModelDescriptor
    device = 'cuda' if torch.cuda.is_available() else 'cpu'
    net = ModelLoader().load_from_file(str(path))
    if not isinstance(net, ImageModelDescriptor):
        raise ValueError('Expected an image restoration model')
    half = device == 'cuda' and net.supports_half
    net.eval().to(device)
    if half:
        net.half()
    torch.backends.cudnn.benchmark = True  # the same tile sizes over and over: the fastest kernels are found once
    backend = f'CUDA {torch.version.cuda}{", FP16" if half else ""}' if device == 'cuda' else 'CPU'
    print(f'{path.name}: PyTorch {torch.__version__}, {backend}', flush=True)
    if device == 'cuda':
        print(torch.cuda.get_device_name(), flush=True)
    else:
        torch.set_num_threads(max(1, (os.cpu_count() or 2) - 1))

    @torch.inference_mode()
    def run(x):
        t = torch.from_numpy(x).to(device, non_blocking=True)
        out = net(t.half() if half else t)
        return out.float().clamp_(0, 1).cpu().numpy()
    run.device = backend
    run.tile = 0 if device == 'cuda' else 192
    run.multiple = max(8, net.size_requirements.multiple_of)
    run.free = torch.cuda.empty_cache if device == 'cuda' else (lambda: None)
    return run


def out_of_memory(error):
    text = (type(error).__name__ + ' ' + str(error)).lower()
    return 'out of memory' in text or 'outofmemory' in text or 'e_outofmemory' in text or '887a0005' in text


def infer(image, run, label=None):
    # Whole images on the graphics card; a smaller tile each time the card runs out of memory, kept for the rest
    while True:
        try:
            return infer_tiles(image, run, getattr(run, 'tile', 192), label)
        except Exception as error:
            if not out_of_memory(error) or run.tile == 128:
                raise
            run.tile = 1024 if run.tile == 0 else max(128, run.tile // 2)
            getattr(run, 'free', lambda: None)()
            print(f'Out of graphics memory: tiles of {run.tile} pixels from here', flush=True)


def infer_tiles(image, run, size, label=None):
    import numpy as np
    from PIL import Image
    w, h = image.size
    rgb = np.asarray(image.convert('RGB'), dtype=np.float32) / 255
    multiple = getattr(run, 'multiple', 8)
    if not size or (w <= size and h <= size):
        step, overlap = max(w, h), 0
    else:
        step, overlap = size, 24 if size <= 256 else 32
    result = None
    # Overlap gives convolutions context at tile boundaries.
    columns, rows = (w + step - 1) // step, (h + step - 1) // step
    for y in range(0, h, step):
        for x in range(0, w, step):
            if label:
                part = (y // step) * columns + x // step + 1
                count = columns * rows
                status(f'{label} - tile {part}/{count}' if count > 1 else label)
            a, b = max(0, x-overlap), max(0, y-overlap)
            tile = rgb[b:y+step+overlap, a:x+step+overlap]
            th, tw = tile.shape[:2]
            tile = np.pad(tile, ((0, -th % multiple), (0, -tw % multiple), (0, 0)), mode='edge')
            batch = np.ascontiguousarray(tile.transpose(2, 0, 1)[None])
            out = run(batch)
            scale = out.shape[-1] // batch.shape[-1]
            if not scale or out.shape != (1, 3, batch.shape[2]*scale, batch.shape[3]*scale) or not np.isfinite(out).all():
                raise ValueError('Expected finite RGB NCHW output with integer scale')
            size_out = w*scale, h*scale
            if max(size_out) > 16384 or size_out[0]*size_out[1] > 67108864:
                raise ValueError('Output exceeds texture budget')
            if result is None:
                result = Image.new('RGB', size_out)
            if size_out != result.size:
                raise ValueError('Variable model scale')
            pixels = np.clip(out[0].transpose(1, 2, 0)*255+.5, 0, 255).astype('uint8')
            patch = Image.fromarray(pixels).crop(((x-a)*scale, (y-b)*scale,
                min(tw, x-a+step)*scale, min(th, y-b+step)*scale))
            result.paste(patch, (x*scale, y*scale))
    if 'A' in image.getbands() or 'transparency' in image.info:
        result.putalpha(image.convert('RGBA').getchannel('A').resize(result.size, Image.Resampling.LANCZOS))
    return result


def texture_progress(clean, upscale, names):
    # Texture filenames contain the original game content keys. Include the
    # ordered model contents so replacing weights in place starts a new batch.
    key = hashlib.sha256(b'redskies-textures-v1')
    for path in (clean, upscale):
        if path:
            with path.open('rb') as model_file:
                key.update(hashlib.file_digest(model_file, 'sha256').digest())
        else:
            key.update(bytes(32))
    key.update('\n'.join(sorted(names)).encode('utf8'))
    return Path('textures/refine-progress') / key.hexdigest()


def source_images(game, assets, work):
    status('Extracting original textures')
    cache = Path('textures/local-source')

    def extract(source):
        subprocess.run([Path.cwd() / 'RedSkies.exe', '--prepare', '--dump-local-textures',
                        '--game='+str(source.resolve())], check=True, stdout=sys.stdout, stderr=sys.stderr)
        return set((cache / 'current.txt').read_text().splitlines())

    names = extract(game)
    archive = assets / 'airplanes.zip'
    if archive.is_file():
        status('Extracting aircraft textures')
        aircraft = work / 'aircraft'
        aircraft.mkdir()
        with zipfile.ZipFile(archive) as z:
            for i, member in enumerate(z.infolist()):
                if member.filename.lower().endswith('.bin'):
                    (aircraft / f'{i}.bin').write_bytes(z.read(member))
        names.update(extract(aircraft))
    return cache, names


def textures(args, work):
    from PIL import Image
    status('Loading selected models')
    pipeline = []
    for stage, path in [('Clean', args.clean), ('Upscale', args.upscale)]:
        if path:
            status(f'Loading {path.name}')
            pipeline.append((stage, model(path)))
    if not pipeline and args.kind != 'materials':
        raise ValueError('Select a model')
    assets = bundles(args.game, work / 'disc', aircraft_only=True)
    cache, names = source_images(args.game, assets, work)
    files = sorted(cache / name for name in names)
    if not files:
        raise ValueError('No source images')
    if args.kind == 'materials':
        from skies_materials import generate
        output = work / 'output'
        output.mkdir()
        generate(files, cache, output, status, args.source_mode, args.material_ai)
        (output / '.redskies-sources').write_text(str(len(names)))  # the game's total, for the launcher's status
        return output
    output = texture_progress(args.clean, args.upscale, names)
    output.mkdir(parents=True, exist_ok=True)
    from concurrent.futures import ThreadPoolExecutor

    def save(image, name):
        # Publish only fully encoded images as resumable checkpoints. Fast compression: the build turns them into
        # BC7 DDS straight after
        part = work / (name + '.part.png')
        image.save(part, compress_level=1)
        part.replace(output / name)

    # the next image is read and the last ones written while the graphics card works on this one
    with ThreadPoolExecutor(max(2, min(6, (os.cpu_count() or 2) // 2))) as pool:
        pending = []
        todo = [file for file in files if not (output / file.name).is_file()]
        def load(file):
            with Image.open(file) as source:
                source.load()
                return source.copy()
        ahead = pool.submit(load, todo[0]) if todo else None
        for i, file in enumerate(todo, 1):
            image = ahead.result()
            ahead = pool.submit(load, todo[i]) if i < len(todo) else None
            for stage, run in pipeline:
                image = infer(image, run, f'{run.device} - {stage} {i}/{len(todo)}')
            pending.append(pool.submit(save, image, file.name))
            while len(pending) > 8:  # a few large images in memory at most
                pending.pop(0).result()
        for job in pending:
            job.result()
    (output / '.redskies-sources').write_text(str(len(names)))  # the game's total, for the launcher's status
    return output


# Cutscenes: the game writes each as lossless MP4 (RedSkies.exe --dump-local-videos, FFmpeg fetched once), every
# frame goes through the models, and the result is H.264 in movies/replacement/_local/<name>.mp4 at the same frame
# rate and frame count, which the game plays in place of the Bink picture (its sound stays the game's). Frames are
# encoded in segments as they are made: a stopped build resumes at the last finished segment.
FFMPEG = Path('tools/ffmpeg/ffmpeg-9.1-essentials_build/bin')
SEGMENT = 240              # frames a resumable piece
MAX_W, MAX_H = 4096, 2304  # what Windows' H.264 decoder plays


def video_progress(clean, upscale):
    key = hashlib.sha256(b'redskies-videos-v1')
    for path in (clean, upscale):
        if path:
            with path.open('rb') as model_file:
                key.update(hashlib.file_digest(model_file, 'sha256').digest())
        else:
            key.update(bytes(32))
    return Path('movies/refine-progress') / key.hexdigest()


def probe(file):
    out = subprocess.run([FFMPEG / 'ffprobe.exe', '-v', 'error', '-select_streams', 'v:0', '-count_packets',
                          '-show_entries', 'stream=width,height,r_frame_rate,nb_read_packets', '-of',
                          'default=noprint_wrappers=1', file], check=True, capture_output=True, text=True).stdout
    info = dict(line.split('=', 1) for line in out.splitlines() if '=' in line)
    return int(info['width']), int(info['height']), info['r_frame_rate'], int(info['nb_read_packets'])


def video_codec(ffmpeg):
    """NVIDIA's hardware encoder when the card has one (the CPU stays free for the models), else x264"""
    test = subprocess.run([ffmpeg, '-v', 'error', '-f', 'lavfi', '-i', 'color=size=256x256:rate=30', '-frames:v', '2',
                           '-c:v', 'h264_nvenc', '-f', 'null', '-'], capture_output=True)
    if test.returncode == 0:
        return ['-c:v', 'h264_nvenc', '-preset', 'p7', '-tune', 'hq', '-rc', 'vbr', '-cq', '16', '-b:v', '0',
                '-profile:v', 'high', '-pix_fmt', 'yuv420p']
    return X264


X264 = ['-c:v', 'libx264', '-preset', 'medium', '-crf', '14', '-profile:v', 'high', '-pix_fmt', 'yuv420p']


def videos(args):
    import numpy as np
    from PIL import Image
    status('Loading selected models')
    pipeline = []
    for stage, path in [('Clean', args.clean), ('Upscale', args.upscale)]:
        if path:
            status(f'Loading {path.name}')
            pipeline.append((stage, model(path)))
    if not pipeline:
        raise ValueError('Select a model')
    status('Extracting original videos')
    subprocess.run([Path.cwd() / 'RedSkies.exe', '--prepare', '--dump-local-videos', '--game=' + str(args.game.resolve())],
                   check=True, stdout=sys.stdout, stderr=sys.stderr)
    ffmpeg = FFMPEG / 'ffmpeg.exe'
    if not ffmpeg.is_file() or not (FFMPEG / 'ffprobe.exe').is_file():
        raise ValueError('FFmpeg is missing from tools/ffmpeg')
    files = sorted(Path('movies/local-source').glob('*.mp4'))
    if not files:
        raise ValueError('No source videos')
    output = Path('movies/replacement/_local')
    output.mkdir(parents=True, exist_ok=True)
    (output / '.redskies-generated').write_text('videos')
    (output / '.redskies-sources').write_text(str(len(files)))  # the game's total, for the launcher's status
    progress = video_progress(args.clean, args.upscale)
    codec = video_codec(ffmpeg)
    print('Video encoder:', codec[1], flush=True)
    progress.mkdir(parents=True, exist_ok=True)
    device = pipeline[-1][1].device
    for i, file in enumerate(files, 1):
        done = progress / (file.stem + '.done')
        final = output / (file.stem + '.mp4')
        if done.is_file() and final.is_file():
            continue
        w, h, rate, frames = probe(file)
        if not frames:
            continue
        parts = progress / file.stem
        parts.mkdir(exist_ok=True)
        count = (frames + SEGMENT - 1) // SEGMENT
        size = w * h * 3
        decoder = subprocess.Popen([ffmpeg, '-v', 'error', '-i', file, '-map', '0:v:0', '-fps_mode', 'passthrough',
                                    '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'], stdout=subprocess.PIPE,
                                   stderr=sys.stderr)
        # frames are read ahead on a thread of their own while the models work
        decoded = queue.Queue(maxsize=24)

        def read_frames():
            while True:
                raw = decoder.stdout.read(size)
                decoded.put(raw if len(raw) == size else None)
                if len(raw) != size:
                    return
        reader = threading.Thread(target=read_frames, daemon=True)
        reader.start()
        try:
            n = 0
            ended = False
            for seg in range(count):
                piece = parts / f'{seg:05d}.mp4'
                want = min(SEGMENT, frames - seg * SEGMENT)
                if piece.is_file():  # made by an earlier run: its frames are read past
                    for _ in range(want):
                        if not ended and decoded.get() is None:
                            ended = True
                    n += want
                    continue
                encoder, writer, made = None, None, 0
                encoded = queue.Queue(maxsize=8)
                part = parts / 'current.mp4'
                for _ in range(want):
                    raw = None if ended else decoded.get()
                    if raw is None:
                        ended = True
                        break
                    n += 1
                    status(f'{device} - Video {i}/{len(files)} {file.stem} - frame {n}/{frames}')
                    image = Image.frombuffer('RGB', (w, h), raw, 'raw', 'RGB', 0, 1)
                    for stage, run in pipeline:
                        image = infer(image, run)
                    # a whole multiple of the original size (its shape exactly), within what Windows decodes
                    k = max(1, min(image.width // w, MAX_W // w, MAX_H // h))
                    if (w * k) % 2 or (h * k) % 2:  # 4:2:0 video needs even sizes
                        k = k - 1 if k > 2 else 2
                    if image.size != (w * k, h * k):
                        image = image.resize((w * k, h * k), Image.Resampling.LANCZOS)
                    if encoder is None:
                        encoder = subprocess.Popen(
                            [ffmpeg, '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s',
                             f'{image.width}x{image.height}', '-framerate', rate, '-i', '-',
                             *(codec if min(image.size) >= 256 else X264),
                             '-movflags', '+faststart', part], stdin=subprocess.PIPE, stdout=sys.stdout,
                            stderr=sys.stderr)

                        def write_frames(pipe=encoder.stdin):
                            # a failed encoder still takes its frames (thrown away): the build never waits on it,
                            # and its exit code reports the failure
                            failed = False
                            while (data := encoded.get()) is not None:
                                if not failed:
                                    try:
                                        pipe.write(data)
                                    except OSError:
                                        failed = True
                            try:
                                pipe.close()
                            except OSError:
                                pass
                        writer = threading.Thread(target=write_frames, daemon=True)
                        writer.start()
                    encoded.put(image.tobytes())  # written to the encoder on its own thread
                    made += 1
                if encoder is not None:
                    encoded.put(None)
                    writer.join()
                    if encoder.wait() != 0:
                        raise ValueError(f'FFmpeg could not encode {file.stem}')
                if made != want:
                    raise ValueError(f'{file.stem}: {n} of {frames} frames could be read')
                part.replace(piece)
        finally:
            decoder.kill()
            decoder.wait()
        status(f'Joining {file.stem}')
        listing = parts / 'list.txt'
        listing.write_text(''.join(f"file '{p.resolve().as_posix()}'\n" for p in sorted(parts.glob('[0-9]*.mp4'))),
                           encoding='utf8')
        joined = parts / 'joined.mp4'
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'concat', '-safe', '0', '-i', listing, '-c', 'copy',
                        '-movflags', '+faststart', joined], check=True, stdout=sys.stdout, stderr=sys.stderr)
        _, _, _, made = probe(joined)
        if made != frames:
            raise ValueError(f'{file.stem}: joined {made} frames of {frames}')
        joined.replace(final)
        done.write_text(str(frames))
        shutil.rmtree(parts, ignore_errors=True)


PRESETS = ('low', 'medium', 'high')
# the mesh generator's version, kept in each preset's .redskies-generated: a preset made by an older one is rebuilt
# (2: curved PN patches over every smooth or faceted curve, bevelled hard edges; launcher.cpp checks it too)
MESH_GENERATOR = 'meshes 2'
WORK_PREFIX = 'refine-work-'
# what a work folder holds: one left by an older version (tempfile's tmp*) is recognised by these alone
WORK_PARTS = {'assets', 'aircraft', 'disc', 'output'}


def remove_tree(path):
    """a folder deleted, retried while antivirus or the indexer holds a file in it; True when it is gone"""
    import time
    for attempt in range(20):
        shutil.rmtree(path, ignore_errors=True)
        if not Path(path).exists():
            return True
        time.sleep(0.5)
    return False


def clean_leftovers():
    """work folders a stopped or failed run left (several GB each), removed before anything else; only while this
    run holds refine.lock, so no other build is using them"""
    for root in (Path('meshes'), Path('textures'), Path('movies')):
        if not root.is_dir():
            continue
        for path in root.iterdir():
            if not path.is_dir():
                continue
            name = path.name
            old = name.startswith('tmp') and len(name) == 11 and {p.name for p in path.iterdir()} <= WORK_PARTS
            if name.startswith(WORK_PREFIX) or old:
                status(f'Removing an earlier run\'s work folder {path}')
                remove_tree(path)


def clean_caches(kind):
    """after the results are in place: the resumable progress and the extracted sources, which a new build makes
    again (the original textures in a few seconds, the lossless videos from the disc)"""
    caches = {'textures': ['textures/refine-progress', 'textures/local-source'],
              'materials': ['textures/local-source'],
              'meshes': ['textures/local-source'],
              'videos': ['movies/refine-progress', 'movies/local-source']}
    for folder in caches.get(kind, []):
        if Path(folder).is_dir():
            status(f'Removing {folder}')
            remove_tree(folder)


def publish(args):
    root = Path('textures' if args.kind == 'materials' else args.kind)
    folder = root / 'replacement'
    folder.mkdir(parents=True, exist_ok=True)
    live = folder / ('_materials' if args.kind == 'materials' else '_local')
    backup = root / ('materials-backup' if args.kind == 'materials' else 'refine-backup')
    if args.kind == 'meshes':
        preset = PRESETS[args.quality]
        live = live / preset
        live.parent.mkdir(exist_ok=True)
        backup = root / ('refine-backup-' + preset)
    for path in (live, backup):
        if path.exists() and not (path / '.redskies-generated').is_file():
            raise ValueError(f'Move the unrecognized folder {path} before building')
    if backup.exists() and not live.exists():
        backup.rename(live)
    work = Path(tempfile.mkdtemp(prefix=WORK_PREFIX, dir=root))
    try:
        if args.kind != 'meshes':
            output = textures(args, work)
        else:
            output = work / 'output'
            output.mkdir()
            meshes(args, work, output)
        (output / '.redskies-generated').write_text(MESH_GENERATOR if args.kind == 'meshes' else args.kind)
        status('Activating results')
        if backup.exists():
            shutil.rmtree(backup)
        if live.exists():
            live.rename(backup)
        try:
            output.rename(live)
        except OSError:
            if backup.exists():
                backup.rename(live)
            raise
        if backup.exists():
            shutil.rmtree(backup)
    finally:
        if not remove_tree(work):
            status(f'Could not remove {work}; it goes at the next build')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('kind', choices=['meshes', 'textures', 'materials', 'videos'])
    parser.add_argument('game', type=Path)
    parser.add_argument('--quality', type=int, choices=range(3), default=1)
    parser.add_argument('--lod-quality', type=int, choices=range(4), default=3)
    parser.add_argument('--source-mode', choices=['vanilla', 'manual', 'processed'], default='vanilla')
    parser.add_argument('--clean', type=Path)
    parser.add_argument('--upscale', type=Path)
    parser.add_argument('--material-ai', type=int, choices=range(4), default=0)
    args = parser.parse_args()
    # below normal priority, inherited by the build workers and the texture dump: the game stays smooth meanwhile
    import ctypes
    ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), 0x4000)
    import msvcrt
    with open('refine.lock', 'a+b') as lock:
        msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        clean_leftovers()
        if args.kind == 'videos':
            videos(args)
        elif args.kind == 'meshes':
            selected = [args.quality]
            if args.lod_quality < args.quality:
                selected.append(args.lod_quality)
            root = Path('meshes/replacement/_local')
            def current(q):
                marker = root / PRESETS[q] / '.redskies-generated'
                return marker.is_file() and marker.read_text().strip() == MESH_GENERATOR
            missing = [q for q in selected if not all((root / PRESETS[q] / file).is_file()
                       for file in ('local.rsp', 'ModelDetails.csv', 'OriginalModels.csv')) or not current(q)]
            # Complete the pair without redoing an installed partner. An
            # explicit rebuild with both present only refreshes the normal tier.
            for q in missing or selected[:1]:
                args.quality = q
                status('Building ' + PRESETS[q] + ' models')
                publish(args)
        else:
            publish(args)
        clean_caches(args.kind)
        status('Ready')


if __name__ == '__main__':
    # appended: setup.ps1 starts the log afresh and its install steps come first
    with open('refine.log', 'a', encoding='utf8', buffering=1) as log:
        sys.stdout = sys.stderr = log
        try:
            main()
        except BaseException:
            import traceback
            traceback.print_exc()
            sys.exit(1)
