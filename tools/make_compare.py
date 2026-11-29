"""Makes the README comparison: DJI Studio export (top) vs osv2pano (bottom), no audio.

    pip install av opencv-python numpy
    python tools/make_compare.py DJI_equirect.mp4 osv2pano_pano.mp4 out.mp4 out.jpg \
        DJI_START OURS_START SEG_START SEG_LEN STILL_T

Times are in seconds of the original clip (DJI_START: where the DJI export starts, OURS_START: the
--start used for osv2pano). BOXES are blurred in both halves (used to hide parked cars).
"""
import av, numpy as np, cv2, sys
from fractions import Fraction
from av.codec.hwaccel import HWAccel
dji, ours, out_mp4, out_jpg = sys.argv[1:5]
dji_start, ours_start, seg_start, seg_len, still_t = map(float, sys.argv[5:10])
W, H = 1600, 800
FPS = 60000 / 1001
# blur boxes in output pixels (x0, y0, x1, y1): the horizon at the left / right seam of the panorama
BOXES = [(0, 360, 130, 455), (W - 40, 360, W, 455)]
def frames(p, t0):
    c = av.open(p, hwaccel=HWAccel('cuda'))
    for f in c.decode(c.streams.video[0]):
        t = float(f.pts * f.time_base)
        if t + 1e-3 < t0: continue
        yield t, f.reformat(width=W, height=H, format='rgb24').to_ndarray()
MASK = np.zeros((H, W), np.float32)
for x0, y0, x1, y1 in BOXES:
    MASK[y0:y1, x0:x1] = 1
MASK = cv2.GaussianBlur(MASK, (0, 0), 14)[..., None]  # soft edges
def blur(img):
    soft = cv2.GaussianBlur(img, (0, 0), 10)
    img[:] = (img * (1 - MASK) + soft * MASK).astype(np.uint8)
def label(img, t):
    cv2.rectangle(img, (0, 0), (len(t) * 20 + 20, 46), (0, 0, 0), -1)
    cv2.putText(img, t, (10, 33), cv2.FONT_HERSHEY_SIMPLEX, 1.0, (255, 255, 255), 2, cv2.LINE_AA)
o = av.open(out_mp4, 'w')
vs = o.add_stream('libx264', rate=Fraction(30000, 1001))
vs.width, vs.height, vs.pix_fmt = W, H * 2, 'yuv420p'
vs.options = {'crf': '25', 'preset': 'slow', 'movflags': '+faststart'}
n = 0; wrote_still = False
for (ta, a), (tb, b) in zip(frames(dji, dji_start + seg_start), frames(ours, seg_start - ours_start)):
    if ta - dji_start > seg_start + seg_len: break
    n += 1
    if n % 2: continue
    a = a.copy(); b = b.copy(); blur(a); blur(b)
    label(a, 'DJI Studio'); label(b, 'osv2pano')
    img = np.vstack([a, b])
    if not wrote_still and ta - dji_start >= still_t:
        cv2.imwrite(out_jpg, cv2.cvtColor(img, cv2.COLOR_RGB2BGR), [cv2.IMWRITE_JPEG_QUALITY, 88]); wrote_still = True
    for p in vs.encode(av.VideoFrame.from_ndarray(img, format='rgb24')): o.mux(p)
for p in vs.encode(): o.mux(p)
o.close(); print('frames', n // 2)
