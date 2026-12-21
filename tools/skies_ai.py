"""AI estimates for the local material builder (skies_materials), run on the graphics card when there is one.

  Standard (tier 1): PBRify Remix NormalV3 / RoughnessV2 give per-pixel normals and roughness learned from scanned
                     PBR materials; CLIP ViT-L/14 picks the material class of textures whose names say little.
  High (tier 2):     adds Marigold IID appearance v1.1, a per-pixel roughness and metallic estimate (CUDA only).
  Ultra (tier 3):    SigLIP 2 So400m voting with CLIP, and CLIPSeg regions (snapped to the texture's edges, each
                     checked by SigLIP 2) so an atlas or a vehicle sheet gets a material per region. All open
                     downloads, no account needed.

Models come from material_models (downloaded once, checked by SHA-256). Everything runs in half precision on CUDA with
cuDNN autotuning; large images are tiled with feathered seams so graphics memory never spills, and a tile size is
halved for the rest of the build when the card runs out of memory.
"""
import os

os.environ.setdefault('HF_HUB_OFFLINE', '1')  # local folders only: nothing here fetches behind the manifest's back
os.environ.setdefault('TRANSFORMERS_OFFLINE', '1')
os.environ.setdefault('HF_HUB_DISABLE_TELEMETRY', '1')
os.environ.setdefault('HF_HUB_DISABLE_PROGRESS_BARS', '1')  # no progress bars in refine.log
os.environ.setdefault('TRANSFORMERS_VERBOSITY', 'error')

import numpy as np

import material_models

# kind -> CLIP prompts ("a close-up texture of ..."). Kinds match skies_materials.RULES; 'skip' is effect art
PROMPTS = {
    'paint': ['painted metal aircraft panels with rivets', 'colourful painted vehicle body', 'enamel paint on sheet metal',
              'a painted airship hull', 'camouflage paint on metal'],
    'bare': ['bare steel metal', 'brushed aluminium sheet', 'chrome machine parts', 'a metal grating',
             'steel girders and bolts', 'gun metal'],
    'alloy': ['polished brass', 'shiny gold metal', 'copper sheet', 'bronze'],
    'rust': ['rusty corroded metal', 'flaking rust and old paint'],
    'wood': ['wooden planks', 'a wooden crate', 'weathered wood boards', 'tree bark'],
    'rock': ['rock cliff face', 'rough stone', 'sand and dirt ground', 'grass terrain seen from above', 'gravel'],
    'masonry': ['a brick wall', 'concrete', 'a building facade with windows', 'roof tiles', 'plaster wall',
                'asphalt road'],
    'glass': ['a glass window', 'a glass cockpit canopy', 'reflective glass panes'],
    'organic': ['fabric cloth', 'canvas', 'a rubber tyre', 'leaves and foliage', 'human skin and face',
                'leather', 'rope'],
    'print': ['a printed sign with large lettering', 'a poster', 'a logo decal', 'a printed paper map',
              'a neon sign'],
    'skip': ['a fire and explosion effect', 'a smoke particle', 'a glowing light flare', 'a water splash effect',
             'a user interface icon'],
}


# kind -> short CLIPSeg phrases (it segments by a few words, not by sentences). No 'skip': an effect is not a region
SEG_PROMPTS = {
    'paint': ['painted metal', 'painted panel'],
    'bare': ['bare steel', 'chrome metal', 'metal grating'],
    'alloy': ['brass', 'gold'],
    'rust': ['rust'],
    'wood': ['wood', 'wooden planks'],
    'rock': ['rock', 'sand', 'grass'],
    'masonry': ['brick wall', 'concrete', 'roof tiles'],
    'glass': ['glass window'],
    'organic': ['fabric', 'rubber tyre', 'leaves', 'skin'],
    'print': ['printed text', 'logo'],
}


class MaterialAI:
    def __init__(self, tier, status=print):
        import cuda_dlls  # noqa: F401  (the CUDA libraries on the DLL path first)
        import torch
        self.torch = torch
        self.tier = tier
        self.cuda = torch.cuda.is_available()
        self.dev = torch.device('cuda' if self.cuda else 'cpu')
        self.half = torch.float16 if self.cuda else torch.float32
        self.tile = 1024 if self.cuda else 512
        if self.cuda:
            torch.backends.cudnn.benchmark = True
            backend = f'CUDA {torch.version.cuda}, FP16 - {torch.cuda.get_device_name()}'
        else:
            torch.set_num_threads(max(1, (os.cpu_count() or 2) - 1))
            backend = 'CPU'
        print(f'AI materials: PyTorch {torch.__version__}, {backend}', flush=True)

        status('Checking PBRify models')
        folder = material_models.ensure('pbrify', status)
        from spandrel import ModelLoader
        self.pbrify = {}
        for key, name in (('normal', '1x-PBRify_NormalV3.pth'), ('rough', '1x-PBRify_RoughnessV2.pth')):
            d = ModelLoader().load_from_file(str(folder / name))
            dtype = self.half if d.supports_half else torch.float32
            self.pbrify[key] = (d.model.to(self.dev).eval().to(dtype), dtype,
                                max(8, getattr(d.size_requirements, 'multiple_of', 1) or 1))

        # the material classifiers: CLIP ViT-L/14, joined in Ultra by SigLIP 2 So400m. Their votes are averaged: on
        # the game's sheets SigLIP 2 alone spread its confidence and left aircraft liveries undecided, CLIP alone is
        # less exact on regions; together each covers the other
        self.classifiers = []
        for name in ('clip', 'siglip') if tier >= 3 else ('clip',):
            self.classifiers.append(self._load_classifier(name, status))
        self.kinds = list(PROMPTS)

        # Ultra: CLIPSeg's per-pixel scores for each material, the regions of an atlas
        self.seg = None
        if tier >= 3:
            status('Checking CLIPSeg model')
            folder = material_models.ensure('clipseg', status)
            from transformers import CLIPSegForImageSegmentation, CLIPTokenizer
            self.seg = CLIPSegForImageSegmentation.from_pretrained(str(folder), dtype=self.half).to(self.dev).eval()
            tok = CLIPTokenizer.from_pretrained(str(folder))
            phrases = [(kind, p) for kind, ps in SEG_PROMPTS.items() for p in ps]
            self.seg_kinds = list(SEG_PROMPTS)
            self.seg_index = torch.tensor([self.seg_kinds.index(k) for k, _ in phrases], device=self.dev)
            t = tok([p for _, p in phrases], padding=True, return_tensors='pt')
            self.seg_ids, self.seg_mask = t['input_ids'].to(self.dev), t['attention_mask'].to(self.dev)
            self.seg_mean = torch.tensor([0.485, 0.456, 0.406], device=self.dev).view(1, 3, 1, 1)
            self.seg_std = torch.tensor([0.229, 0.224, 0.225], device=self.dev).view(1, 3, 1, 1)

        self.marigold = None
        if tier >= 2:
            if not self.cuda:
                status('Marigold needs an NVIDIA card with CUDA: using Standard AI materials')
                print('Marigold skipped: no CUDA device', flush=True)
            else:
                status('Checking Marigold model')
                folder = material_models.ensure('marigold', status)
                from diffusers import MarigoldIntrinsicsPipeline
                from diffusers.utils import logging as diffusers_logging
                diffusers_logging.disable_progress_bar()
                pipe = MarigoldIntrinsicsPipeline.from_pretrained(str(folder), variant='fp16', dtype=torch.float16)
                pipe = pipe.to(self.dev)
                pipe.set_progress_bar_config(disable=True)
                self.marigold = pipe

    # ------------------------------------------------------------------ helpers
    def _oom(self, error):
        text = (type(error).__name__ + ' ' + str(error)).lower()
        return 'out of memory' in text or 'outofmemory' in text

    def _resize(self, t, h, w):
        F = self.torch.nn.functional
        if t.shape[-2:] == (h, w):
            return t
        if h * w < t.shape[-2] * t.shape[-1]:
            return F.interpolate(t, size=(h, w), mode='area')
        return F.interpolate(t, size=(h, w), mode='bicubic', align_corners=False)

    def _ramp(self, n, ov, lo, hi):
        torch = self.torch
        r = torch.ones(n, device=self.dev)
        if ov:
            edge = (torch.arange(2 * ov, device=self.dev) + .5) / (2 * ov)
            if lo:
                r[:2 * ov] = edge
            if hi:
                r[-2 * ov:] = edge.flip(0)
        return r

    def _run(self, key, x):
        """PBRify model `key` on x (1,3,H,W) 0..1, tiled with feathered overlaps; float32 0..1 out."""
        torch = self.torch
        F = torch.nn.functional
        model, dtype, multiple = self.pbrify[key]
        while True:
            try:
                with torch.inference_mode():
                    _, _, H, W = x.shape
                    tile, ov = self.tile, 32
                    if H <= tile and W <= tile:
                        ph, pw = -H % multiple, -W % multiple
                        xp = F.pad(x, (0, pw, 0, ph), mode='reflect') if ph or pw else x
                        return model(xp.to(dtype)).float()[..., :H, :W].clamp_(0, 1)

                    def starts(n):
                        if n <= tile:
                            return [0]
                        out, p = [], 0
                        while True:
                            out.append(min(p, n - tile))
                            if p + tile >= n:
                                return out
                            p += tile - 2 * ov
                    acc = torch.zeros((1, 3, H, W), device=self.dev)
                    wsum = torch.zeros((1, 1, H, W), device=self.dev)
                    for y in starts(H):
                        for x0 in starts(W):
                            th, tw = min(tile, H), min(tile, W)
                            part = x[..., y:y + th, x0:x0 + tw]
                            ph, pw = -th % multiple, -tw % multiple
                            if ph or pw:
                                part = F.pad(part, (0, pw, 0, ph), mode='reflect')
                            pred = model(part.to(dtype)).float()[..., :th, :tw]
                            w = (self._ramp(th, ov, y > 0, y + th < H)[:, None] *
                                 self._ramp(tw, ov, x0 > 0, x0 + tw < W)[None, :])[None, None]
                            acc[..., y:y + th, x0:x0 + tw] += pred * w
                            wsum[..., y:y + th, x0:x0 + tw] += w
                    return (acc / wsum.clamp_min(1e-6)).clamp_(0, 1)
            except Exception as error:  # noqa: BLE001
                if not self._oom(error) or self.tile <= 256:
                    raise
                self.tile //= 2
                if self.cuda:
                    torch.cuda.empty_cache()
                print(f'Out of graphics memory: PBRify tiles of {self.tile} pixels from here', flush=True)

    @staticmethod
    def _softmax(v):
        e = np.exp(v - v.max())
        return e / e.sum()

    def _load_classifier(self, name, status):
        torch = self.torch
        status(f'Checking {material_models.LABELS[name]} model')
        folder = material_models.ensure(name, status)
        c = {'siglip': name == 'siglip'}
        if c['siglip']:
            from transformers import AutoModel, AutoTokenizer
            c['model'] = AutoModel.from_pretrained(str(folder), dtype=self.half).to(self.dev).eval()
            tok = AutoTokenizer.from_pretrained(str(folder))
            c['size'] = 384
            c['mean'] = torch.full((1, 3, 1, 1), .5, device=self.dev)
            c['std'] = torch.full((1, 3, 1, 1), .5, device=self.dev)
        else:
            from transformers import CLIPModel, CLIPTokenizer
            c['model'] = CLIPModel.from_pretrained(str(folder), dtype=self.half).to(self.dev).eval()
            tok = CLIPTokenizer.from_pretrained(str(folder))
            c['size'] = 224
            c['mean'] = torch.tensor([0.48145466, 0.4578275, 0.40821073], device=self.dev).view(1, 3, 1, 1)
            c['std'] = torch.tensor([0.26862954, 0.26130258, 0.27577711], device=self.dev).view(1, 3, 1, 1)
        model, embeds = c['model'], []
        with torch.inference_mode():
            for kind, prompts in PROMPTS.items():
                texts = [f'a close-up texture of {p}' for p in prompts]
                if c['siglip']:  # SigLIP was trained on text padded to 64 tokens
                    t = tok(texts, padding='max_length', max_length=64, truncation=True, return_tensors='pt')
                    e = model.text_model(input_ids=t['input_ids'].to(self.dev)).pooler_output.float()
                else:
                    t = tok(texts, padding=True, return_tensors='pt').to(self.dev)
                    out = model.text_model(input_ids=t['input_ids'], attention_mask=t.get('attention_mask'))
                    e = model.text_projection(out.pooler_output).float()
                embeds.append(e / e.norm(dim=-1, keepdim=True))  # every prompt kept: a kind scores by its best
        c['prompt_kind'] = torch.tensor([i for i, e in enumerate(embeds) for _ in range(len(e))], device=self.dev)
        c['text'] = torch.cat(embeds)
        c['scale'] = float(model.logit_scale.detach().float().exp())
        return c

    # ------------------------------------------------------------------ classification
    def _probs(self, views):
        """{kind: probability} for the views of one image (a list of (1,3,H,W) 0..1 of any sizes): each classifier's
        scores averaged over the views, its softmax over the kinds, the classifiers' probabilities averaged"""
        torch = self.torch
        F = torch.nn.functional
        total = np.zeros(len(self.kinds))
        with torch.inference_mode():
            for c in self.classifiers:
                s = c['size']
                x = torch.cat([F.interpolate(v, size=(s, s), mode='bicubic', antialias=True, align_corners=False)
                               for v in views]).clamp(0, 1)
                x = ((x - c['mean']) / c['std']).to(self.half)
                out = c['model'].vision_model(pixel_values=x).pooler_output
                f = (out if c['siglip'] else c['model'].visual_projection(out)).float()
                f = f / f.norm(dim=-1, keepdim=True)
                logits = (c['scale'] * f @ c['text'].T).mean(0)
                best = torch.full((len(self.kinds),), -1e9, device=self.dev).scatter_reduce(
                    0, c['prompt_kind'], logits, reduce='amax')
                total += self._softmax(best.cpu().numpy())
        return dict(zip(self.kinds, (total / len(self.classifiers)).tolist()))

    def _guided(self, guide, p, r, eps):
        """He's guided filter: p's edges moved onto the guide image's own (CLIPSeg works at 352 px, its regions are
        blobs that cross the texture's real edges)"""
        F = self.torch.nn.functional

        def box(t):
            return F.avg_pool2d(F.pad(t, (r, r, r, r), mode='replicate'), 2 * r + 1, stride=1)
        mi, mp = box(guide), box(p)
        a = (box(guide * p) - mi * mp) / (box(guide * guide) - mi * mi + eps)
        b = mp - a * mi
        return box(a) * guide + box(b)

    def _regions(self, x, h, w):
        """{kind: weight HxW float32} for an image holding several materials, or None for one. CLIPSeg proposes
        where each material is, the guided filter snaps that to the texture's edges, and the classifier (SigLIP 2)
        checks each sizeable region on its own crop."""
        torch = self.torch
        F = torch.nn.functional
        with torch.inference_mode():
            n = len(self.seg_index)
            pix = F.interpolate(x, size=(352, 352), mode='bicubic', antialias=True, align_corners=False).clamp(0, 1)
            pix = ((pix - self.seg_mean) / self.seg_std).to(self.half).expand(n, -1, -1, -1)
            logits = self.seg(input_ids=self.seg_ids, attention_mask=self.seg_mask, pixel_values=pix).logits.float()
            if logits.dim() == 2:
                logits = logits[None]
            k = len(self.seg_kinds)
            per_kind = torch.full((k, *logits.shape[-2:]), -1e4, device=self.dev).scatter_reduce(
                0, self.seg_index.view(-1, 1, 1).expand_as(logits), logits, reduce='amax')
            s = min(1.0, 512 / max(h, w))
            wh, ww = max(16, round(h * s)), max(16, round(w * s))
            work = self._resize(x, wh, ww).clamp(0, 1)
            guide = work.mean(1, keepdim=True)
            r = max(2, round(max(wh, ww) / 48))
            p = torch.softmax(F.interpolate(per_kind[None], size=(wh, ww), mode='bilinear', align_corners=False), 1)
            # CLIPSeg's regions are blobs: where the texture is flat they have no edge to follow, and a blob's outline
            # showed in the maps as a blotch. Regions are made of colour-and-place clusters instead (k-means, a coarse
            # SLIC), each taking the material CLIPSeg votes for most over its pixels, so every region edge is one of
            # the texture's own colour edges
            yy, xx = torch.meshgrid(torch.linspace(0, 1, wh, device=self.dev), torch.linspace(0, 1, ww, device=self.dev),
                                    indexing='ij')
            feat = torch.cat([work[0], .35 * yy[None], .35 * xx[None]]).flatten(1).T  # (N, 5)
            gen = torch.Generator(self.dev).manual_seed(5)
            centres = feat[torch.randint(len(feat), (12,), device=self.dev, generator=gen)].clone()
            for _ in range(8):
                assign = torch.cdist(feat, centres).argmin(1)
                sums = torch.zeros_like(centres).index_add_(0, assign, feat)
                counts = torch.bincount(assign, minlength=len(centres)).clamp_min(1)[:, None].float()
                centres = torch.where(counts > 1, sums / counts, centres)
            votes = torch.zeros(len(centres), k, device=self.dev).index_add_(0, assign, p[0].flatten(1).T)
            label = votes.argmax(1)[assign].view(wh, ww)
            area = torch.bincount(label.flatten(), minlength=k).float() / label.numel()
            keep = [i for i in torch.argsort(area, descending=True).tolist() if area[i] >= .04][:5]
        if len(keep) < 2:
            return None
        # each region checked on its own: its bounding box, the rest of the box filled with the region's mean colour
        final = {}
        with torch.inference_mode():
            # clusters of the small kinds join the material they vote for next
            label = torch.tensor(keep, device=self.dev)[votes[:, keep].argmax(1)][assign].view(wh, ww)
            for i in keep:
                mask = label == i
                ys, xs = torch.nonzero(mask, as_tuple=True)
                if len(ys) == 0:
                    continue
                y0, y1, x0, x1 = int(ys.min()), int(ys.max()) + 1, int(xs.min()), int(xs.max()) + 1
                crop, m = work[..., y0:y1, x0:x1], mask[y0:y1, x0:x1]
                fill = (crop * m).sum((2, 3), keepdim=True) / m.sum().clamp_min(1)
                probs = self._probs([torch.where(m, crop, fill)])
                proposed = self.seg_kinds[i]
                best = max(probs, key=probs.get)
                # only what the classifier confirms on the crop counts; an unconfirmed region ('?') keeps the
                # texture's own material (CLIPSeg alone mistook paint for masonry and bright paint for brass)
                # over 11 kinds a clear choice; glass more so (flat grey concrete and dark navy paint passed for it)
                sure = probs[best] >= (.7 if best == 'glass' else .35 if best == proposed else .6)
                final[i] = best if best != 'skip' and sure else '?'
            kinds = sorted(set(final.values()))
            if len(kinds) < 2:
                return None
            onehot = torch.stack([sum((label == i).float() for i, kd in final.items() if kd == kind) for kind in kinds])
            soft = self._guided(guide, onehot[None], max(1, r // 2), 1e-3).clamp_min(0)
            soft = self._resize(soft, h, w).clamp_min(0)
            soft = soft / soft.sum(1, keepdim=True).clamp_min(1e-6)
        return {kind: soft[0, j].cpu().numpy() for j, kind in enumerate(kinds)}

    # ------------------------------------------------------------------ analysis
    def analyse(self, rgb):
        """rgb: HxWx3 uint8. -> dict of float32 arrays at HxW: normal (x, y up as OpenGL, z), rough 0..1; probs
        {kind: p}; with Marigold also mrough and metal 0..1."""
        torch = self.torch
        F = torch.nn.functional
        h, w = rgb.shape[:2]
        x = torch.from_numpy(np.array(rgb, dtype=np.uint8, copy=True)).to(self.dev)
        x = x.permute(2, 0, 1)[None].float() / 255
        # PBRify learned from 1-2K scans: a vanilla 128-256 px texture is enlarged first, so its bumps span the
        # texel sizes the model knows, then the maps come back down to the texture's own size
        long = max(h, w)
        scale = min(4.0, 512 / long) if long < 512 else 1.0
        work = self._resize(x, max(8, round(h * scale)), max(8, round(w * scale))).clamp(0, 1)
        n = self._run('normal', work) * 2 - 1
        n[:, 1] = -n[:, 1]  # PBRify writes DirectX green (down): Red Skies reads OpenGL's (up)
        r = self._run('rough', work)
        r = r[:, 0:1] * .299 + r[:, 1:2] * .587 + r[:, 2:3] * .114
        n = self._resize(n, h, w)
        n = n / n.norm(dim=1, keepdim=True).clamp_min(1e-6)
        r = self._resize(r, h, w).clamp(0, 1)
        result = {'normal': n[0].permute(1, 2, 0).cpu().numpy(), 'rough': r[0, 0].cpu().numpy()}

        # the classifier sees the whole texture and a centre crop at native detail
        s = min(h, w, 512)
        crop = x[..., (h - s) // 2:(h - s) // 2 + s, (w - s) // 2:(w - s) // 2 + s]
        result['probs'] = self._probs([x, crop])
        if self.seg is not None:
            regions = self._regions(x, h, w)
            if regions:
                result['regions'] = regions

        if self.marigold is not None:
            with torch.inference_mode():
                g = torch.Generator(self.dev).manual_seed(123)
                o = self.marigold(x[0], num_inference_steps=4, ensemble_size=1,
                                  processing_resolution=min(768, max(512, long)), generator=g, output_type='pt')
                pred = o.prediction.float().to(self.dev)
                mat = self._resize(pred[1:2], h, w).clamp(0, 1)  # [albedo, material]: material R rough, G metal
            result['mrough'] = mat[0, 0].cpu().numpy()
            result['metal'] = mat[0, 1].cpu().numpy()
        return result
