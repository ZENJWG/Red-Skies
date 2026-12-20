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
    import numpy as np
    if path.suffix.lower() == '.onnx':
        import onnxruntime as ort
        options = ort.SessionOptions()
        options.intra_op_num_threads = min(6, os.cpu_count() or 1)
        session = ort.InferenceSession(str(path), options, providers=['CPUExecutionProvider'])
        inp, = session.get_inputs()
        dtype = {'tensor(float)': np.float32, 'tensor(float16)': np.float16}[inp.type]
        def run(x):
            return session.run(None, {inp.name: x.astype(dtype)})[0]
        run.device = 'CPU'
        return run
    import torch
    sys.path.append(str(TOOLS / 'model-loader'))
    from spandrel import ModelLoader, ImageModelDescriptor
    device = 'cuda' if torch.cuda.is_available() else 'cpu'
    net = ModelLoader().load_from_file(str(path))
    if not isinstance(net, ImageModelDescriptor):
        raise ValueError('Expected an image restoration model')
    net.eval().to(device)
    backend = f'CUDA {torch.version.cuda}' if device == 'cuda' else 'CPU'
    print(f'{path.name}: PyTorch {torch.__version__}, {backend}', flush=True)
    if device == 'cuda':
        print(torch.cuda.get_device_name(), flush=True)

    @torch.inference_mode()
    def run(x):
        return net(torch.from_numpy(x).to(device)).cpu().float().numpy()
    run.device = backend
    return run


def infer(image, run, label=None):
    import numpy as np
    from PIL import Image
    w, h = image.size
    rgb = np.asarray(image.convert('RGB'), dtype=np.float32) / 255
    result = None
    # Overlap gives convolutions context at tile boundaries.
    for y in range(0, h, 192):
        for x in range(0, w, 192):
            if label:
                columns = (w + 191) // 192
                count = columns * ((h + 191) // 192)
                part = (y // 192) * columns + x // 192 + 1
                status(f'{label} - tile {part}/{count}' if count > 1 else label)
            a, b = max(0, x-24), max(0, y-24)
            tile = rgb[b:y+216, a:x+216]
            th, tw = tile.shape[:2]
            tile = np.pad(tile, ((0, -th % 8), (0, -tw % 8), (0, 0)), mode='edge')
            batch = np.ascontiguousarray(tile.transpose(2, 0, 1)[None])
            out = run(batch)
            scale = out.shape[-1] // batch.shape[-1]
            if not scale or out.shape != (1, 3, batch.shape[2]*scale, batch.shape[3]*scale) or not np.isfinite(out).all():
                raise ValueError('Expected finite RGB NCHW output with integer scale')
            size = w*scale, h*scale
            if max(size) > 16384 or size[0]*size[1] > 67108864:
                raise ValueError('Output exceeds texture budget')
            if result is None:
                result = Image.new('RGB', size)
            if size != result.size:
                raise ValueError('Variable model scale')
            pixels = np.clip(out[0].transpose(1, 2, 0)*255+.5, 0, 255).astype('uint8')
            patch = Image.fromarray(pixels).crop(((x-a)*scale, (y-b)*scale,
                min(tw, x-a+192)*scale, min(th, y-b+192)*scale))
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
        generate(files, cache, output, status, args.source_mode)
        return output
    output = texture_progress(args.clean, args.upscale, names)
    output.mkdir(parents=True, exist_ok=True)
    for i, file in enumerate(files, 1):
        if (output / file.name).is_file():
            continue
        with Image.open(file) as source:
            image = source
            for stage, run in pipeline:
                image = infer(image, run, f'{run.device} - {stage} {i}/{len(files)}')
            # Publish only fully encoded images as resumable checkpoints.
            part = work / 'current.png'
            image.save(part)
            part.replace(output / file.name)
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
    progress = video_progress(args.clean, args.upscale)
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
        try:
            n = 0
            for seg in range(count):
                piece = parts / f'{seg:05d}.mp4'
                want = min(SEGMENT, frames - seg * SEGMENT)
                if piece.is_file():  # made by an earlier run: its frames are read past
                    for _ in range(want):
                        if len(decoder.stdout.read(size)) != size:
                            break
                    n += want
                    continue
                encoder, made = None, 0
                part = parts / 'current.mp4'
                for _ in range(want):
                    raw = decoder.stdout.read(size)
                    if len(raw) != size:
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
                             f'{image.width}x{image.height}', '-framerate', rate, '-i', '-', '-c:v', 'libx264',
                             '-preset', 'slow', '-crf', '14', '-profile:v', 'high', '-pix_fmt', 'yuv420p',
                             '-movflags', '+faststart', part], stdin=subprocess.PIPE, stdout=sys.stdout,
                            stderr=sys.stderr)
                    encoder.stdin.write(np.asarray(image, dtype=np.uint8).tobytes())
                    made += 1
                if encoder is not None:
                    encoder.stdin.close()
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
    with tempfile.TemporaryDirectory(dir=root) as temp:
        work = Path(temp)
        if args.kind != 'meshes':
            output = textures(args, work)
        else:
            output = work / 'output'
            output.mkdir()
            meshes(args, work, output)
        (output / '.redskies-generated').write_text(args.kind)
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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('kind', choices=['meshes', 'textures', 'materials', 'videos'])
    parser.add_argument('game', type=Path)
    parser.add_argument('--quality', type=int, choices=range(3), default=1)
    parser.add_argument('--lod-quality', type=int, choices=range(4), default=3)
    parser.add_argument('--source-mode', choices=['vanilla', 'manual', 'processed'], default='vanilla')
    parser.add_argument('--clean', type=Path)
    parser.add_argument('--upscale', type=Path)
    args = parser.parse_args()
    import msvcrt
    with open('refine.lock', 'a+b') as lock:
        msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        if args.kind == 'videos':
            videos(args)
        elif args.kind == 'meshes':
            selected = [args.quality]
            if args.lod_quality < args.quality:
                selected.append(args.lod_quality)
            root = Path('meshes/replacement/_local')
            missing = [q for q in selected if not all((root / PRESETS[q] / file).is_file()
                       for file in ('local.rsp', 'ModelDetails.csv', 'OriginalModels.csv'))]
            # Complete the pair without redoing an installed partner. An
            # explicit rebuild with both present only refreshes the normal tier.
            for q in missing or selected[:1]:
                args.quality = q
                status('Building ' + PRESETS[q] + ' models')
                publish(args)
        else:
            publish(args)
        status('Ready')


if __name__ == '__main__':
    with open('refine.log', 'w', encoding='utf8', buffering=1) as log:
        sys.stdout = sys.stderr = log
        try:
            main()
        except BaseException:
            import traceback
            traceback.print_exc()
            sys.exit(1)
