"""Air Writing model for AI Models: hand tracking (the Finger Counter models) + a digit CNN.

    C:\\ecm\\ai\\v311\\Scripts\\python.exe train_air_digits.py <out dir> [--hands <dir with finger_counter.*>] [--epochs 6]

Writes <out>/air_writing.espdl + .lm (MediaPipe palm detector + hand landmarks, copied from the
Finger Counter model), <out>/air_writing.dig (28x28x1 int8 digit classifier, ESP-DL) and
<out>/air_writing.txt (task=airwrite). Upload them with upload_model.py <out>/air_writing.

The CNN learns MNIST (0..1 input, white on black) with augmentation for thick / thin / tilted digits.
render() is the same drawing the app does on the P4 (apps/ai_models/airwrite.c): strokes fitted into
a 20x20 box, ~2.4 px wide lines, centre of mass moved to the middle - like MNIST was made.
"""
import argparse, math, os, shutil, sys
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

S = 28


# ── the drawing the P4 does (keep in step with airwrite.c) ────────────────────────────────────
def render(strokes, R=1.2):
    pts = np.concatenate([np.asarray(s, np.float32) for s in strokes])
    mn, mx = pts.min(0), pts.max(0)
    size = max(mx[0] - mn[0], mx[1] - mn[1], 1e-3)
    k = 20.0 / size
    off = (S - (mx - mn) * k) / 2

    def draw(shift):
        img = np.zeros((S, S), np.float32)
        yy, xx = np.mgrid[0:S, 0:S].astype(np.float32) + 0.5
        d = np.full((S, S), 1e9, np.float32)
        for s in strokes:
            q = (np.asarray(s, np.float32) - mn) * k + off + shift
            if len(q) == 1:
                q = np.vstack([q, q])
            for a, b in zip(q[:-1], q[1:]):
                ab = b - a
                L = float(ab @ ab)
                t = np.clip(((xx - a[0]) * ab[0] + (yy - a[1]) * ab[1]) / L, 0, 1) if L > 1e-6 else np.zeros_like(xx)
                dx, dy = xx - (a[0] + t * ab[0]), yy - (a[1] + t * ab[1])
                d = np.minimum(d, np.sqrt(dx * dx + dy * dy))
        img = np.clip(R + 0.5 - d, 0, 1)
        return img

    img = draw(np.zeros(2, np.float32))
    m = img.sum()
    if m > 0:
        yy, xx = np.mgrid[0:S, 0:S].astype(np.float32) + 0.5
        com = np.array([(img * xx).sum() / m, (img * yy).sum() / m], np.float32)
        img = draw(np.round(np.array([S / 2, S / 2], np.float32) - com))
    return np.round(img * 255).astype(np.uint8)


# ── digits written as strokes (a check of the whole path, not training data) ──────────────────
def arc(cx, cy, rx, ry, a0, a1, n=16):
    return [(cx + rx * math.cos(math.radians(a0 + (a1 - a0) * i / n)), cy + ry * math.sin(math.radians(a0 + (a1 - a0) * i / n)))
            for i in range(n + 1)]


STROKES = {
    0: [[arc(50, 50, 30, 46, -90, 270)]],
    1: [[[(50, 0), (50, 100)]], [[(32, 18), (50, 0), (50, 100)]]],
    2: [[arc(50, 28, 28, 26, 200, 360) + [(66, 52), (22, 100), (82, 100)]]],
    3: [[arc(48, 25, 28, 24, 210, 450) + arc(48, 74, 30, 26, 270, 510)[1:]]],
    4: [[[(55, 0), (15, 65), (85, 65)], [(62, 30), (62, 100)]], [[(22, 0), (22, 58), (80, 58)], [(66, 0), (66, 100)]]],
    5: [[[(78, 0), (28, 0), (24, 44)] + arc(48, 68, 30, 30, 230, 500)[1:]]],
    6: [[[(72, 4), (45, 0), (24, 25), (18, 60)] + arc(48, 70, 30, 28, 180, 540)[1:]]],
    7: [[[(15, 0), (85, 0), (40, 100)]], [[(15, 0), (85, 0), (40, 100)], [(35, 52), (75, 52)]]],
    8: [[[(50 + 26 * math.sin(2 * t), 50 - 48 * math.cos(t)) for t in np.linspace(0, 2 * math.pi, 40)]]],
    9: [[arc(48, 28, 26, 26, 0, 360) + [(74, 30), (70, 100)]]],
}


def stroke_samples():
    out = []
    for d, variants in STROKES.items():
        for v in variants:
            for wob in range(4):                                   # slanted / squashed / shaky copies
                rng = np.random.default_rng(d * 10 + wob)
                sh, sx = rng.uniform(-0.25, 0.25), rng.uniform(0.7, 1.2)
                s2 = []
                for s in v:
                    p = np.asarray(s, np.float32)
                    p = np.stack([p[:, 0] * sx + p[:, 1] * sh, p[:, 1]], 1) + rng.normal(0, 1.2, p.shape)
                    s2.append(p * 3)                               # camera pixels
                out.append((d, render(s2)))
    return out


# ── the network ───────────────────────────────────────────────────────────────────────────────
class Net(nn.Module):
    def __init__(self):
        super().__init__()
        self.c1 = nn.Conv2d(1, 16, 3, padding=1)
        self.c2 = nn.Conv2d(16, 32, 3, padding=1)
        self.c3 = nn.Conv2d(32, 64, 3, padding=1)
        self.f1 = nn.Linear(64 * 3 * 3, 64)
        self.f2 = nn.Linear(64, 10)

    def forward(self, x):
        x = F.max_pool2d(F.relu(self.c1(x)), 2)      # 14
        x = F.max_pool2d(F.relu(self.c2(x)), 2)      # 7
        x = F.max_pool2d(F.relu(self.c3(x)), 2)      # 3
        return self.f2(F.relu(self.f1(torch.flatten(x, 1))))


def augment(x):
    """random tilt / size / shift / shear, then thicker or thinner lines (air writing is never neat)"""
    n = x.shape[0]
    ang = (torch.rand(n) - 0.5) * math.radians(30)
    sc = 0.8 + torch.rand(n) * 0.35
    sh = (torch.rand(n) - 0.5) * 0.4
    tx, ty = (torch.rand(n) - 0.5) * 0.2, (torch.rand(n) - 0.5) * 0.2
    c, s = torch.cos(ang) / sc, torch.sin(ang) / sc
    theta = torch.stack([torch.stack([c, -s + sh, tx], 1), torch.stack([s, c, ty], 1)], 1)
    x = F.grid_sample(x, F.affine_grid(theta, x.shape, align_corners=False), align_corners=False)
    r = torch.rand(n)
    thick = F.max_pool2d(x, 3, 1, 1)
    thin = -F.max_pool2d(-x, 3, 1, 1)
    x = torch.where((r < 0.35).view(-1, 1, 1, 1), thick, torch.where((r > 0.85).view(-1, 1, 1, 1), thin, x))
    return x.clamp(0, 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--hands', default=r'C:\ecm\ai\mp_out')
    ap.add_argument('--epochs', type=int, default=6)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    torch.manual_seed(1)

    from torchvision import datasets
    root = os.path.join(a.out, 'mnist')
    tr = datasets.MNIST(root, train=True, download=True)
    te = datasets.MNIST(root, train=False, download=True)
    xtr = tr.data.float().div(255).unsqueeze(1); ytr = tr.targets
    xte = te.data.float().div(255).unsqueeze(1); yte = te.targets

    net = Net()
    opt = torch.optim.Adam(net.parameters(), 1e-3)
    sched = torch.optim.lr_scheduler.OneCycleLR(opt, 3e-3, total_steps=a.epochs * (len(xtr) // 128))
    for ep in range(a.epochs):
        net.train()
        perm = torch.randperm(len(xtr))
        for i in range(0, len(xtr) - 127, 128):
            idx = perm[i:i + 128]
            loss = F.cross_entropy(net(augment(xtr[idx])), ytr[idx], label_smoothing=0.05)
            opt.zero_grad(); loss.backward(); opt.step(); sched.step()
        net.eval()
        with torch.no_grad():
            acc = (net(xte).argmax(1) == yte).float().mean().item()
            acc_aug = (net(augment(xte)).argmax(1) == yte).float().mean().item()
        print(f'epoch {ep + 1}: MNIST test {acc:.4f}, distorted {acc_aug:.4f}', flush=True)

    strokes = stroke_samples()
    with torch.no_grad():
        xs = torch.from_numpy(np.stack([s for _, s in strokes])).float().div(255).unsqueeze(1)
        pf = net(xs).argmax(1).numpy()
    ok = sum(int(p == d) for p, (d, _) in zip(pf, strokes))
    print(f'digits drawn like the P4 does (float): {ok}/{len(strokes)}')

    onx = os.path.join(a.out, 'air_digits.onnx')
    torch.onnx.export(net, torch.zeros(1, 1, S, S), onx, opset_version=13, input_names=['input'],
                      output_names=['logits'], dynamo=False)

    from esp_ppq.api import espdl_quantize_onnx
    from esp_ppq.api.setting import QuantizationSettingFactory
    from esp_ppq.executor import TorchExecutor
    st = QuantizationSettingFactory.espdl_setting()
    calib = [xte[i] for i in range(0, 2560, 10)] + [x for x in xs]
    loader = torch.utils.data.DataLoader(calib, batch_size=1, shuffle=False)
    dig = os.path.join(a.out, 'air_writing.dig')
    g = espdl_quantize_onnx(onnx_import_file=onx, espdl_export_file=dig, calib_dataloader=loader,
                            calib_steps=len(calib), input_shape=[1, 1, S, S], target='esp32p4', num_of_bits=8,
                            collate_fn=lambda b: b.to('cpu').reshape(1, 1, S, S), device='cpu', error_report=False,
                            verbose=0, setting=st)
    ex = TorchExecutor(graph=g, device='cpu')
    n_q = 1000
    hit = sum(int(ex.forward(inputs=xte[i:i + 1])[0].argmax().item() == yte[i].item()) for i in range(n_q))
    hit_s = sum(int(ex.forward(inputs=xs[i:i + 1])[0].argmax().item() == strokes[i][0]) for i in range(len(xs)))
    print(f'int8: MNIST {hit}/{n_q}, drawn digits {hit_s}/{len(xs)}')
    for f in ('air_writing.info', 'air_writing.json'):
        p = os.path.join(a.out, f)
        if os.path.exists(p):
            os.remove(p)

    for ext in ('.espdl', '.lm'):
        shutil.copyfile(os.path.join(a.hands, 'finger_counter' + ext), os.path.join(a.out, 'air_writing' + ext))
    with open(os.path.join(a.out, 'air_writing.txt'), 'w', encoding='utf-8', newline='\n') as t:
        t.write('name=Air Writing\ntask=airwrite\nlabels=0,1,2,3,4,5,6,7,8,9\nconf=0.5\nscale=0.0039215686\noffset=0\n')
    print('done:', ', '.join(f'{f} {os.path.getsize(os.path.join(a.out, f))}' for f in
                             ('air_writing.espdl', 'air_writing.lm', 'air_writing.dig', 'air_writing.txt')))


if __name__ == '__main__':
    main()
