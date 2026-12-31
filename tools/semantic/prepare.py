"""Local inputs only. Each manifest row is scene_group<TAB>image_path.
Variants of one composition must stay in a single group across validation.
The teacher only sees the same RGB supplied to the offline NGX test.
"""
import argparse
import json
from pathlib import Path
import numpy as np
from PIL import Image
import torch
import torch.nn.functional as F
from transformers import SegformerForSemanticSegmentation

# Fixed ADE20K indices. Keep water in other: this dataset cannot validate it.
LABELS = ['other', 'sky', 'vegetation', 'ground', 'person']
IDS = [[2], [4, 9, 17, 29, 66, 72], [3, 6, 11, 13, 34, 46, 52, 91], [12]]
W, H = 1024, 576


@torch.inference_mode()
def annotate(model, rgb, device):
    x = torch.from_numpy(rgb).to(device).permute(2, 0, 1)[None].float()/255
    mean = x.new_tensor([.485, .456, .406])[None, :, None, None]
    std = x.new_tensor([.229, .224, .225])[None, :, None, None]
    # Ensemble the native training size and aspect-preserving views, and their flips.
    maps = []
    for size in [(512, 512), (432, 768), (576, 1024)]:
        z = F.interpolate(x, size, mode='bilinear', align_corners=False, antialias=True)
        z = (z-mean)/std
        logits = model(torch.cat([z, z.flip(-1)])).logits
        prob = logits.softmax(1)
        reduced = torch.stack([prob[:, ids].sum(1) for ids in IDS], 1)
        reduced = torch.cat([1-reduced.sum(1, keepdim=True), reduced], 1)
        maps.append(F.interpolate((reduced[0:1]+reduced[1:2].flip(-1))*.5,
                                  (H//4, W//4), mode='bilinear', align_corners=False))
    return torch.stack(maps).mean(0)[0].clamp(0, 1).cpu().numpy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('manifest', type=Path)
    parser.add_argument('teacher', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    entries = [line.split('\t', 1) for line in args.manifest.read_text('utf-8-sig').splitlines() if line.strip()]
    if not entries or len(entries) >= 512:
        raise ValueError('expected 1 to 511 local captures')
    dest = args.destination
    dest.mkdir()
    device = 'cuda' if torch.cuda.is_available() else 'cpu'
    teacher = SegformerForSemanticSegmentation.from_pretrained(
        str(args.teacher), local_files_only=True, use_safetensors=True).to(device).eval()
    if teacher.config.num_labels != 150 or teacher.config.id2label[12] != 'person':
        raise ValueError('expected ADE20K teacher')
    groups = []
    for i, (group, filename) in enumerate(entries):
        with Image.open(filename) as im:
            frame = np.array(im.convert('RGB').resize((W, H), Image.Resampling.LANCZOS))
        pixels = np.ones((H, W, 4), dtype='<f2')
        pixels[:, :, :3] = frame.astype(np.float32)/255
        pixels.tofile(dest/f'{i}.rgba16')
        target = annotate(teacher, frame, device)
        if not np.isfinite(target).all():
            raise FloatingPointError(filename)
        np.save(dest/f'{i}.labels.npy', target.astype('<f2'), allow_pickle=False)
        groups.append(group)
        print(i, group, np.round(target.mean((1, 2)), 3))
    (dest/'scenes.json').write_text(json.dumps(dict(labels=LABELS, groups=groups, width=W, height=H)), 'utf8')
    if device == 'cuda':
        print('Teacher allocated peak MiB', torch.cuda.max_memory_allocated()/2**20)


if __name__ == '__main__':
    main()
