#!/usr/bin/env python3
# Generates DiscordRunner/src/app.ico: rounded square #5865F2 with a white "D".
# No external dependencies: ICO (BMP-in-ICO, 32bpp BGRA + AND mask).
import struct, os

SS = 4  # supersampling (anti-aliasing)

def cover(shape, w, h):
    """Rasterize shape(x,y)->bool with anti-aliasing; returns [h][w] values 0..1."""
    cov = [[0.0] * w for _ in range(h)]
    for yy in range(h * SS):
        for xx in range(w * SS):
            if shape(((xx + 0.5) / (SS * w), (yy + 0.5) / (SS * h))):
                cov[yy // SS][xx // SS] += 1.0 / (SS * SS)
    return cov

def in_rounded_rect(p, x0, y0, x1, y1, r):
    x, y = p
    if x < x0 or x > x1 or y < y0 or y > y1: return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r

def in_rect(p, x0, y0, x1, y1):
    x, y = p; return x0 <= x <= x1 and y0 <= y <= y1

def in_half_annulus(p, cx, cy, r_out, r_in):
    x, y = p
    dx, dy = x - cx, y - cy
    if dx < 0: return False
    return r_in * r_in <= dx * dx + dy * dy <= r_out * r_out

def render(size):
    w = h = size
    bg = cover(lambda p: in_rounded_rect(p, 0.04, 0.04, 0.96, 0.96, 0.20), w, h)
    d1 = cover(lambda p: in_rect(p, 0.27, 0.22, 0.43, 0.78), w, h)          # "D" stem
    d2 = cover(lambda p: in_half_annulus(p, 0.43, 0.5, 0.27, 0.135), w, h)  # "D" bowl
    px = bytearray(w * h * 4)
    BG_R, BG_G, BG_B = 88, 101, 242                                          # #5865F2
    i = 0
    for yy in range(h):
        for xx in range(w):
            b  = bg[yy][xx]
            fg = min(1.0, max(d1[yy][xx], d2[yy][xx]))   # white letter on top
            r_ = BG_R * b * (1 - fg) + 255 * fg
            g_ = BG_G * b * (1 - fg) + 255 * fg
            bl = BG_B * b * (1 - fg) + 255 * fg
            a  = max(b, fg)
            px[i + 0] = int(min(255, bl + 0.5))
            px[i + 1] = int(min(255, g_ + 0.5))
            px[i + 2] = int(min(255, r_ + 0.5))
            px[i + 3] = int(min(255, a * 255 + 0.5))
            i += 4
    return px, w, h

def bmp_entry(px, w, h):
    header = struct.pack('<IiiHHIIiiII', 40, w, h * 2, 1, 32, 0,
                         w * h * 4 + (((w + 31) // 32) * 4) * h, 0, 0, 0, 0)
    rows = bytearray()
    for yy in range(h - 1, -1, -1):           # bottom-up rows
        off = yy * w * 4
        for xx in range(w):
            rows += px[off + xx * 4: off + xx * 4 + 4]
    stride = ((w + 31) // 32) * 4             # AND mask: 0 = opaque (alpha rules)
    mask = bytes(stride * h)
    return header + bytes(rows) + mask

def main():
    # the icon lives in src/, next to app.rc
    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.join(os.path.dirname(here), 'src')
    sizes = [16, 32, 48, 256]
    entries = []
    for s in sizes:
        px, w, h = render(s)
        entries.append((w, h, bmp_entry(px, w, h)))
    out = struct.pack('<HHH', 0, 1, len(entries))
    offset = 6 + 16 * len(entries)
    blob = b''
    for w, h, data in entries:
        out += struct.pack('<BBBBHHII', w % 256, h % 256, 0, 0, 1, 32, len(data), offset)
        blob += data
        offset += len(data)
    path = os.path.join(out_dir, 'app.ico')
    with open(path, 'wb') as f:
        f.write(out + blob)
    print('ok:', os.path.getsize(path), 'bytes')

main()
