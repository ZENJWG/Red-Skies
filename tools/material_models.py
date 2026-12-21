"""AI models for the local material builder, fetched once into models/materials beside RedSkies.exe.

Every file is pinned to one upstream revision and checked against its SHA-256 before use; a file that fails is
deleted and fetched again. Downloads resume after an interruption (<file>.part).

  pbrify   PBRify Remix normal and roughness (Kim2091, CC0 1.0)                       ~18 MB
  clip     CLIP ViT-L/14 zero-shot material classes (OpenAI, MIT)                    ~1.7 GB
  marigold Marigold IID appearance v1.1: roughness and metallic (PRS-ETH, OpenRAIL++) ~2.6 GB
"""
import hashlib
import os
import time
import urllib.request
from pathlib import Path

ROOT = Path('models/materials')

_PBRIFY = 'https://github.com/Kim2091/PBRify_Remix/raw/190db5378909749bdbad0f951b5724ba066ea32d/Models/'
_CLIP = 'https://huggingface.co/openai/clip-vit-large-patch14/resolve/32bd64288804d66eefd0ccbe215aa642df71cc41/'
_MARIGOLD = 'https://huggingface.co/prs-eth/marigold-iid-appearance-v1-1/resolve/e7280a0a0fc5a0df0b36050882b3d8b77da22fd9/'

# name -> [(path under ROOT/name, url, bytes, sha256)]
MODELS = {
    'pbrify': [
        ('1x-PBRify_NormalV3.pth', _PBRIFY + '1x-PBRify_NormalV3.pth', 8942931,
         'b0a18270da765f02eaae3c228203bee0677fc28b2854a562515e4aae9c61223b'),
        ('1x-PBRify_RoughnessV2.pth', _PBRIFY + '1x-PBRify_RoughnessV2.pth', 8938652,
         '7003c39041af64cdb77d5120bd560a2878538fbb14a07657d8fd12aac5773679'),
    ],
    'clip': [(f, _CLIP + f, n, h) for f, n, h in [
        ('config.json', 4519, '8a09b467700c58138c29d53c605b34ebc69beaadd13274a8a2af8ad2c2f4032a'),
        ('merges.txt', 524619, '9fd691f7c8039210e0fced15865466c65820d09b63988b0174bfe25de299051a'),
        ('preprocessor_config.json', 316, '910e70b3956ac9879ebc90b22fb3bc8a75b6a0677814500101a4c072bd7857bd'),
        ('special_tokens_map.json', 389, 'f8c0d6c39aee3f8431078ef6646567b0aba7f2246e9c54b8b99d55c22b707cbf'),
        ('tokenizer.json', 2224003, 'a83e0809aa4c3af7208b2df632a7a69668c6d48775b3c3fe4e1b1199d1f8b8f4'),
        ('tokenizer_config.json', 905, 'deef455e52fa5e8151e339add0582e4235f066009601360999d3a9cda83b1129'),
        ('vocab.json', 961143, '3f0c4f7d2086b61b38487075278ea9ed04edb53a03cbb045b86c27190fa8fb69'),
        ('model.safetensors', 1710540580, 'a2bf730a0c7debf160f7a6b50b3aaf3703e7e88ac73de7a314903141db026dcb'),
    ]],
    'marigold': [(f, _MARIGOLD + f, n, h) for f, n, h in [
        ('model_index.json', 970, '4c79fb2538d674c6cb282352c4dad97da96ba113be30c5ae27d288a7768956af'),
        ('scheduler/scheduler_config.json', 533, '506414f187b3d1e96d8b3e121bca0e35158ece49b76b34d22dd756ca6332bd76'),
        ('text_encoder/config.json', 633, '6b34b0bf6cff02e2afe88145740ef5e0316caf7add8307c8ec0b021a7923cc42'),
        ('text_encoder/model.fp16.safetensors', 680820392,
         'bc1827c465450322616f06dea41596eac7d493f4e95904dcb51f0fc745c4e13f'),
        ('tokenizer/merges.txt', 524619, '9fd691f7c8039210e0fced15865466c65820d09b63988b0174bfe25de299051a'),
        ('tokenizer/special_tokens_map.json', 460, 'f118ab3a983206e4f32583448de6bd6aae4ee21869135cef1f5848a753cdaab6'),
        ('tokenizer/tokenizer_config.json', 855, '516314ccab66918d7cb647480ac27abd3520d14e1e5825aac99f50c851c16071'),
        ('tokenizer/vocab.json', 1059962, 'e089ad92ba36837a0d31433e555c8f45fe601ab5c221d4f607ded32d9f7a4349'),
        ('unet/config.json', 1814, '19d755338baaffe293170b01527b32b006236bd5cc38c22b32932a31598c050d'),
        ('unet/diffusion_pytorch_model.fp16.safetensors', 1731973872,
         '6c7ab00d751edc8ac26a56d6d5bdcef600f2577b7ec708bea9cbac3fb12eda39'),
        ('vae/config.json', 711, '52dbd493c4a9bd8d46867790f61f0bc4bc441d509ada5e07ce6c1c81c3c89da5'),
        ('vae/diffusion_pytorch_model.fp16.safetensors', 167335342,
         '3e4c08995484ee61270175e9e7a072b66a6e4eeb5f0c266667fe1f45b90daf9a'),
    ]],
}

_SIGLIP = 'https://huggingface.co/google/siglip2-so400m-patch14-384/resolve/e8e487298228002f3d8a82e0cd5c8ea9c567f57f/'
_CLIPSEG = 'https://huggingface.co/CIDAS/clipseg-rd64-refined/resolve/999e0328d9e10b484360c477313983f9afdd7050/'

# Ultra (tier 3); both open downloads (no account or licence gate, unlike SAM 3), Apache 2.0
MODELS['siglip'] = [(f, _SIGLIP + f, n, h) for f, n, h in [   # SigLIP 2 So400m/14 384 px, Google  ~4.6 GB
    ('config.json', 559, '73477b47ae9a395f008f993ebd8fb5c16ce0b5e8419ffdf2f5b2183b260f9cff'),
    ('preprocessor_config.json', 394, 'fb2817d3523ca3b666c859f15320c7138416bc38ffc515e2963f78c868c51c90'),
    ('special_tokens_map.json', 636, 'baec30ea10906f16adb8c18af7a34023002c1746542612b8b41c9f09e1351351'),
    ('tokenizer_config.json', 47164, '14afe629fe4959b9e0d51e1852b8d9f7ad074f90a1a7125a4fcdd17f06e78fc8'),
    ('tokenizer.json', 34363039, 'cb9140fae3ac5122c972d37adf83e1248471a38147ad76f8215c8872c6fd8322'),
    ('tokenizer.model', 4241003, '61a7b147390c64585d6c3543dd6fc636906c9af3865a5548f27f31aee1d4c8e2'),
    ('model.safetensors', 4544143072, '9f4f4a49f908ef0c979bce8ff5a5c0e88882dc6c5dc4304387cbbd152558e2c2'),
]]
MODELS['clipseg'] = [(f, _CLIPSEG + f, n, h) for f, n, h in [  # CLIPSeg rd64 refined, CIDAS  ~0.6 GB
    ('config.json', 4732, 'c023375966d31b3b1392764f7bd91df47098ce19f62f11b0263d8eedcf708bcd'),
    ('merges.txt', 524619, '9fd691f7c8039210e0fced15865466c65820d09b63988b0174bfe25de299051a'),
    ('preprocessor_config.json', 380, '4fb09ebcfd7651205ca8299b993c30088e5535ef350a72d46c5c4580eeac0440'),
    ('special_tokens_map.json', 472, 'c4864a9376a8401918425bed71fc14fc0e81f9b59ec45c1cf96cccb2df508eac'),
    ('tokenizer_config.json', 974, '4c75d57fd9bd0be8478ad2d6f8b9cebdd4a45338eb108547329c2b6333476ca6'),
    ('vocab.json', 1059962, 'e089ad92ba36837a0d31433e555c8f45fe601ab5c221d4f607ded32d9f7a4349'),
    ('model.safetensors', 603049496, 'd00ca85d6b859f9d07b7cfb8ef26fe9771cb275b34c9368f2ecf603139307f55'),
]]

LABELS = {'pbrify': 'PBRify', 'clip': 'CLIP', 'marigold': 'Marigold', 'siglip': 'SigLIP 2', 'clipseg': 'CLIPSeg'}


def _sha256(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1 << 22), b''):
            h.update(block)
    return h.hexdigest()


def _verified(path, size, digest):
    """A finished file is checked once; a stamp beside it (size, mtime, hash) spares hashing gigabytes every build."""
    if not path.is_file() or path.stat().st_size != size:
        return False
    stamp = path.with_name(path.name + '.ok')
    key = f'{size} {path.stat().st_mtime_ns} {digest}'
    if stamp.is_file() and stamp.read_text(encoding='ascii', errors='replace') == key:
        return True
    if _sha256(path) != digest:
        return False
    stamp.write_text(key, encoding='ascii')
    return True


def _fetch(url, dest, size, digest, report):
    part = dest.with_name(dest.name + '.part')
    for attempt in range(4):
        have = part.stat().st_size if part.is_file() else 0
        if have > size:
            part.unlink()
            have = 0
        request = urllib.request.Request(url, headers={'User-Agent': 'RedSkies-materials/1'})
        if have:
            request.add_header('Range', f'bytes={have}-')
        try:
            with urllib.request.urlopen(request, timeout=60) as response:
                if have and response.status != 206:
                    have = 0  # the server sent the whole file
                with part.open('ab' if have else 'wb') as out:
                    done, last = have, 0.0
                    while chunk := response.read(1 << 20):
                        out.write(chunk)
                        done += len(chunk)
                        if time.monotonic() - last > .5:
                            report(done, size)
                            last = time.monotonic()
            if part.stat().st_size == size and _sha256(part) == digest:
                os.replace(part, dest)
                return
            part.unlink(missing_ok=True)  # complete but wrong: fetch it afresh
        except OSError as error:
            print(f'{dest.name}: {error} (attempt {attempt + 1})', flush=True)
            time.sleep(2 * (attempt + 1))
    raise RuntimeError(f'Could not download a verified copy of {dest.name}')


def ensure(name, status=print):
    """The folder holding model `name`, every file present and verified, downloading what is missing."""
    folder = ROOT / name
    files = MODELS[name]
    label = LABELS[name]
    missing = [f for f in files if not _verified(folder / f[0], f[2], f[3])]
    total = sum(f[2] for f in missing)
    done_before = 0
    shown = [-1]  # the last percentage reported: a stalled or slow download repeats nothing into refine.log

    def show(done):
        percent = 100 * done // max(total, 1)
        if percent != shown[0]:
            shown[0] = percent
            status(f'Downloading {label} model - {percent}%')
    for path, url, size, digest in missing:
        dest = folder / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.with_name(dest.name + '.ok').unlink(missing_ok=True)

        def report(done, _size, base=done_before):
            show(base + done)
        show(done_before)
        _fetch(url, dest, size, digest, report)
        _verified(dest, size, digest)
        done_before += size
    return folder


if __name__ == '__main__':
    import sys
    for model in sys.argv[1:] or MODELS:
        print(ensure(model))
