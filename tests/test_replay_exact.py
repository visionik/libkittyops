"""Pixel-exact Kitty Graphics Protocol reference emulator & replay verifier.

Parses emitted Kitty APC streams (including tmux DCS passthrough, zlib o=z,
chunked m=1/0, temp-file t=t, a=T, a=t, a=f, a=c with strict r==c non-overlap
enforcement, a=a, cropped/sub-cell a=p, a=d d=I/d=i, and terminal storage_bytes
ENOSPC accounting) and replays them onto a virtual RGBA canvas to assert exact
0-pixel error against ground-truth frames across all terminal profiles.
"""

from __future__ import annotations

import base64
import os
import re
import unittest
import zlib
from dataclasses import dataclass, field

import kittyops

_TOKEN_RE = re.compile(
    rb"\x1bPtmux;(.*?)(?<!\x1b)\x1b\\"
    rb"|\x1b_G([^;\x1b]*)(?:;([^\x1b]*))?\x1b\\"
    rb"|\x1b\[(\d+);(\d+)H",
    re.S,
)


@dataclass
class _Image:
    width: int
    height: int
    frames: dict[int, bytearray] = field(default_factory=dict)
    current_frame: int = 1
    placed: bool = False
    placements: dict[int, tuple[int, int, int, int, int, int, int]] = field(default_factory=dict)
    # placement_id -> (dst_x, dst_y, src_x, src_y, src_w, src_h, z)

    def storage_bytes(self) -> int:
        return self.width * self.height * 4 * len(self.frames)


class KittyReferenceTerminal:
    """Reference Kitty Graphics Protocol state machine enforcing spec & libghostty rules."""

    def __init__(
        self,
        fb_w: int,
        fb_h: int,
        *,
        cell_w: int = 10,
        cell_h: int = 20,
        storage_bytes: int = 320_000_000,
        max_escape_bytes: int = 0,
        expect_tmux: bool = False,
    ) -> None:
        self.fb_w = fb_w
        self.fb_h = fb_h
        self.cell_w = cell_w
        self.cell_h = cell_h
        self.storage_limit = storage_bytes
        self.max_escape_bytes = max_escape_bytes
        self.expect_tmux = expect_tmux
        self.images: dict[int, _Image] = {}
        self.cursor_row = 1
        self.cursor_col = 1
        self.peak_storage = 0
        self.stats = {"a=T": 0, "a=t": 0, "a=f": 0, "a=c": 0, "a=a": 0, "a=p": 0, "a=d": 0, "tmux": 0}
        self._chunk_hdr: dict[str, str] | None = None
        self._chunk_payload = bytearray()

    def resident_bytes(self) -> int:
        return sum(img.storage_bytes() for img in self.images.values())

    def _check_storage(self) -> None:
        used = self.resident_bytes()
        if used > self.peak_storage:
            self.peak_storage = used
        if self.storage_limit > 0 and used > self.storage_limit:
            raise AssertionError(f"ENOSPC: resident image bytes {used} > storage_limit {self.storage_limit}")

    def _decode_rgba(self, raw: bytes, fmt: int, w: int, h: int, compressed: bool) -> bytearray:
        data = zlib.decompress(raw) if compressed else raw
        bpp = 4 if fmt == 32 else 3
        need = w * h * bpp
        if len(data) < need:
            raise AssertionError(f"short pixel payload: got {len(data)} want {need} ({w}x{h} f={fmt})")
        if bpp == 4:
            return bytearray(data[:need])
        out = bytearray(w * h * 4)
        out[0::4] = data[0:need:3]
        out[1::4] = data[1:need:3]
        out[2::4] = data[2:need:3]
        out[3::4] = b"\xff" * (w * h)
        return out

    def _load_payload(self, kv: dict[str, str], b64_bytes: bytes) -> bytes:
        raw = base64.b64decode(b64_bytes) if b64_bytes else b""
        medium = kv.get("t", "d")
        if medium == "t":
            path = raw.decode("utf-8")
            assert "tty-graphics-protocol" in os.path.basename(path), f"t=t missing marker: {path}"
            with open(path, "rb") as f:
                data = f.read()
            os.unlink(path)
            return data
        return raw

    def feed(self, stream: bytes) -> None:
        pos = 0
        for m in _TOKEN_RE.finditer(stream):
            if m.group(1) is not None:
                self.stats["tmux"] += 1
                inner = m.group(1).replace(b"\x1b\x1b", b"\x1b")
                self._feed_unwrapped(inner)
            elif m.group(2) is not None:
                if self.expect_tmux:
                    raise AssertionError(f"unwrapped Kitty APC in tmux mode: {m.group(0)[:80]!r}")
                self._handle_apc(m.group(2), m.group(3) or b"", len(m.group(0)))
            else:
                self.cursor_row = int(m.group(4))
                self.cursor_col = int(m.group(5))
            pos = m.end()
        if self.expect_tmux and b"\x1b_G" in stream[pos:]:
            raise AssertionError("trailing unwrapped Kitty APC in tmux mode")

    def _feed_unwrapped(self, stream: bytes) -> None:
        for m in _TOKEN_RE.finditer(stream):
            if m.group(2) is not None:
                self._handle_apc(m.group(2), m.group(3) or b"", len(m.group(0)))
            elif m.group(4) is not None:
                self.cursor_row = int(m.group(4))
                self.cursor_col = int(m.group(5))

    def _handle_apc(self, hdr_bytes: bytes, payload_b64: bytes, total_apc_len: int) -> None:
        if self.max_escape_bytes > 0 and total_apc_len > self.max_escape_bytes:
            raise AssertionError(
                f"APC length {total_apc_len} exceeds terminal max_escape_bytes {self.max_escape_bytes}"
            )
        kv: dict[str, str] = {}
        if hdr_bytes:
            for item in hdr_bytes.decode("ascii").split(","):
                if "=" in item:
                    k, v = item.split("=", 1)
                    kv[k] = v

        more = kv.get("m") == "1"
        if self._chunk_hdr is not None:
            self._chunk_payload.extend(payload_b64)
            if more:
                return
            kv = self._chunk_hdr
            payload_b64 = bytes(self._chunk_payload)
            self._chunk_hdr = None
            self._chunk_payload.clear()
        elif more:
            self._chunk_hdr = kv
            self._chunk_payload = bytearray(payload_b64)
            return

        action = kv.get("a", "t")
        key = f"a={action}"
        if key in self.stats:
            self.stats[key] += 1

        if action in ("T", "t"):
            iid = int(kv.get("i", "1"))
            w = int(kv["s"])
            h = int(kv["v"])
            fmt = int(kv.get("f", "32"))
            raw = self._load_payload(kv, payload_b64)
            rgba = self._decode_rgba(raw, fmt, w, h, kv.get("o") == "z")
            img = _Image(width=w, height=h, frames={1: rgba}, current_frame=1)
            if action == "T":
                pid = int(kv.get("p", "1"))
                ox = int(kv.get("X", "0"))
                oy = int(kv.get("Y", "0"))
                z = int(kv.get("z", "0"))
                dst_x = (self.cursor_col - 1) * self.cell_w + ox
                dst_y = (self.cursor_row - 1) * self.cell_h + oy
                img.placed = True
                img.placements[pid] = (dst_x, dst_y, 0, 0, w, h, z)
            self.images[iid] = img
            self._check_storage()

        elif action == "f":
            iid = int(kv["i"])
            img = self.images[iid]
            w = int(kv["s"])
            h = int(kv["v"])
            fmt = int(kv.get("f", "32"))
            raw = self._load_payload(kv, payload_b64)
            rgba = self._decode_rgba(raw, fmt, w, h, kv.get("o") == "z")
            if "r" not in kv:
                # Create a new animation frame
                next_f = max(img.frames) + 1
                canvas = bytearray(img.width * img.height * 4)
                img.frames[next_f] = canvas
                frame_num = next_f
            else:
                frame_num = int(kv["r"])
                if frame_num not in img.frames:
                    img.frames[frame_num] = bytearray(img.width * img.height * 4)
            dst_x = int(kv.get("x", "0"))
            dst_y = int(kv.get("y", "0"))
            dst = img.frames[frame_num]
            row_bytes = w * 4
            for row in range(h):
                if 0 <= dst_y + row < img.height:
                    d_off = ((dst_y + row) * img.width + dst_x) * 4
                    s_off = row * row_bytes
                    dst[d_off : d_off + row_bytes] = rgba[s_off : s_off + row_bytes]
            self._check_storage()

        elif action == "c":
            iid = int(kv["i"])
            img = self.images[iid]
            src_f = int(kv.get("r", "1"))
            dst_f = int(kv.get("c", "1"))
            cw = int(kv.get("w", str(img.width)))
            ch = int(kv.get("h", str(img.height)))
            dst_x = int(kv.get("x", "0"))
            dst_y = int(kv.get("y", "0"))
            src_x = int(kv.get("X", "0"))
            src_y = int(kv.get("Y", "0"))
            if dst_x + cw > img.width or dst_y + ch > img.height:
                raise AssertionError(f"a=c dst OOB: ({dst_x},{dst_y}) {cw}x{ch} in {img.width}x{img.height}")
            if src_x + cw > img.width or src_y + ch > img.height:
                raise AssertionError(f"a=c src OOB: ({src_x},{src_y}) {cw}x{ch} in {img.width}x{img.height}")
            if src_f == dst_f:
                # Enforce libghostty / Kitty strict disjointness on self-compose
                x_overlaps = max(src_x, dst_x) < min(src_x, dst_x) + cw
                y_overlaps = max(src_y, dst_y) < min(src_y, dst_y) + ch
                if x_overlaps and y_overlaps:
                    raise AssertionError(
                        f"EINVAL: a=c r==c overlap src=({src_x},{src_y}) dst=({dst_x},{dst_y}) {cw}x{ch}"
                    )
            src = img.frames[src_f]
            dst = img.frames[dst_f]
            row_bytes = cw * 4
            for row in range(ch):
                s_off = ((src_y + row) * img.width + src_x) * 4
                d_off = ((dst_y + row) * img.width + dst_x) * 4
                dst[d_off : d_off + row_bytes] = src[s_off : s_off + row_bytes]

        elif action == "a":
            iid = int(kv["i"])
            if "c" in kv:
                self.images[iid].current_frame = int(kv["c"])

        elif action == "p":
            iid = int(kv["i"])
            img = self.images[iid]
            pid = int(kv.get("p", "1"))
            if kv.get("U") == "1":
                img.placed = True
                img.placements[pid] = (0, 0, 0, 0, img.width, img.height, 0)
            else:
                sx = int(kv.get("x", "0"))
                sy = int(kv.get("y", "0"))
                sw = int(kv.get("w", str(img.width - sx)))
                sh = int(kv.get("h", str(img.height - sy)))
                ox = int(kv.get("X", "0"))
                oy = int(kv.get("Y", "0"))
                z = int(kv.get("z", "0"))
                dst_x = (self.cursor_col - 1) * self.cell_w + ox
                dst_y = (self.cursor_row - 1) * self.cell_h + oy
                img.placed = True
                img.placements[pid] = (dst_x, dst_y, sx, sy, sw, sh, z)

        elif action == "d":
            mode = kv.get("d", "a")
            if mode in ("I", "i"):
                iid = int(kv.get("i", "0"))
                if iid in self.images:
                    if mode == "I" or "p" not in kv:
                        del self.images[iid]
                    else:
                        pid = int(kv["p"])
                        self.images[iid].placements.pop(pid, None)
            elif mode in ("a", "A"):
                self.images.clear()

    def composite_rgba(self) -> bytearray:
        """Composite all placed images ordered by z-index onto an fb_w x fb_h RGBA canvas."""
        canvas = bytearray(self.fb_w * self.fb_h * 4)
        draw_list: list[tuple[int, int, _Image, tuple[int, int, int, int, int, int, int]]] = []
        for iid, img in self.images.items():
            for pid, pl in img.placements.items():
                draw_list.append((pl[6], iid * 100 + pid, img, pl))
        draw_list.sort(key=lambda item: (item[0], item[1]))
        for _z, _order, img, (dx, dy, sx, sy, sw, sh, _pz) in draw_list:
            src = img.frames[img.current_frame]
            for row in range(sh):
                ty = dy + row
                if ty < 0 or ty >= self.fb_h or sy + row >= img.height:
                    continue
                x0 = max(0, dx)
                x1 = min(self.fb_w, dx + sw)
                if x1 <= x0:
                    continue
                cut_l = x0 - dx
                n_px = x1 - x0
                s_off = ((sy + row) * img.width + sx + cut_l) * 4
                d_off = (ty * self.fb_w + x0) * 4
                canvas[d_off : d_off + n_px * 4] = src[s_off : s_off + n_px * 4]
        return canvas


def _rgb_to_rgba(rgb: bytes, w: int, h: int) -> bytearray:
    out = bytearray(w * h * 4)
    out[0::4] = rgb[0::3]
    out[1::4] = rgb[1::3]
    out[2::4] = rgb[2::3]
    out[3::4] = b"\xff" * (w * h)
    return out


def _draw_chart_frame(w: int, h: int, shift_x: int, dot_phase: int) -> bytes:
    """Realistic dark Tokyo Night chart with stationary chrome + scrolling plot well."""
    buf = bytearray(w * h * 3)
    # Dark background #1A1B26
    buf[0::3] = b"\x1a" * (w * h)
    buf[1::3] = b"\x1b" * (w * h)
    buf[2::3] = b"\x26" * (w * h)

    def box(x0: int, y0: int, bw: int, bh: int, r: int, g: int, b: int) -> None:
        row_px = bytes([r, g, b]) * bw
        for y in range(y0, min(h, y0 + bh)):
            off = (y * w + x0) * 3
            buf[off : off + bw * 3] = row_px

    # Stationary outer chrome: top header, left Y-axis, bottom footer
    box(16, 12, w - 32, 24, 0x2F, 0x33, 0x4D)
    box(16, 80, 56, h - 130, 0x24, 0x28, 0x3B)
    box(16, h - 34, w - 32, 20, 0x24, 0x28, 0x3B)

    # Scrolling plot well
    px0, py0, px1, py1 = 88, 80, w - 24, h - 56
    for x in range(px0, px1 - 24):
        sx = x - shift_x
        wave = abs(((sx * 7) % 140) - 70)
        cy = py0 + 60 + wave + ((sx // 29) % 4) * 12
        for y in range(max(py0, cy), min(py1, cy + 4)):
            off = (y * w + x) * 3
            buf[off : off + 3] = b"\xf7\x76\x8e"
        for y in range(max(py0, cy + 4), py1):
            off = (y * w + x) * 3
            fade = max(0, 48 - (y - cy) // 3)
            buf[off] = 0x1A + fade
            buf[off + 1] = 0x1B + fade // 3
            buf[off + 2] = 0x26 + fade // 2

    # Live pulsing dot at right edge
    box(px1 - 18, py0 + 120, 10, 10, 0xFF if dot_phase % 2 else 0xBB, 0x77, 0x99)
    return bytes(buf)


def _draw_textured_frame(w: int, h: int, sx: int, sy: int) -> bytes:
    buf = bytearray(w * h * 3)
    for y in range(h):
        ty = (y - sy) & 0xFFFF
        row_off = y * w * 3
        for x in range(w):
            tx = (x - sx) & 0xFFFF
            o = row_off + x * 3
            buf[o] = (tx * 7 + ty * 13 + (ty // 17) * 53) & 0xFF
            buf[o + 1] = ((tx * 11) ^ (ty * 29)) & 0xFF
            buf[o + 2] = ((tx // 9) * 37 + ty * 5) & 0xFF
    return bytes(buf)


class TestKittyProtocolExactReplay(unittest.TestCase):
    def test_2frame_roi_scroll_all_directions_pixel_exact(self) -> None:
        w, h = 640, 420
        caps = kittyops.Caps(placeholders=False, allow_scroll_compose=True, storage_bytes=320_000_000)
        term = KittyReferenceTerminal(w, h, storage_bytes=caps.storage_bytes)
        with kittyops.Encoder(zlib_level=3) as enc:
            prev = None
            for step in range(5):
                curr = _draw_chart_frame(w, h, shift_x=-4 * step, dot_phase=step)
                apc, st = enc.encode_frame(1, prev, curr, w, h, 3, caps)
                term.feed(apc)
                if step >= 1:
                    self.assertEqual(st.mode, kittyops.KOPS_MODE_SCROLL_COMPOSE)
                    self.assertEqual(st.scroll_dx, -4)
                self.assertEqual(term.composite_rgba(), _rgb_to_rgba(curr, w, h), f"2F ROI mismatch step {step}")
                prev = curr

    def test_1frame_disjoint_strip_scroll_all_4_directions_pixel_exact(self) -> None:
        w, h = 640, 420
        # 1 frame RGBA = 1.075 MB; 2 frames = 2.15 MB -> cap at 1.5 MB forces single-frame A=C 1F!
        cap_bytes = 1_500_000
        for dx, dy in [(-8, 0), (8, 0), (0, -8), (0, 8)]:
            caps = kittyops.Caps(placeholders=False, allow_scroll_compose=True, storage_bytes=cap_bytes)
            term = KittyReferenceTerminal(w, h, storage_bytes=cap_bytes)
            with kittyops.Encoder(zlib_level=3) as enc:
                f0 = _draw_textured_frame(w, h, 0, 0)
                f1 = _draw_textured_frame(w, h, dx, dy)
                f2 = _draw_textured_frame(w, h, dx * 2, dy * 2)
                for prev, curr, idx in [(None, f0, 0), (f0, f1, 1), (f1, f2, 2)]:
                    apc, st = enc.encode_frame(2, prev, curr, w, h, 3, caps)
                    term.feed(apc)
                    if idx > 0:
                        self.assertEqual(st.mode, kittyops.KOPS_MODE_SCROLL_COMPOSE)
                        self.assertEqual((st.scroll_dx, st.scroll_dy), (dx, dy))
                    self.assertEqual(
                        term.composite_rgba(),
                        _rgb_to_rgba(curr, w, h),
                        f"1F disjoint-strip mismatch dir=({dx},{dy}) step={idx}",
                    )
                self.assertEqual(term.stats["a=a"], 0, "1F mode must never allocate frame 2 / emit a=a")
                self.assertLessEqual(term.peak_storage, cap_bytes)

    def test_stripe_layer_scroll_and_cache_pixel_exact(self) -> None:
        vp_x, vp_y, vp_w, vp_h = 20, 40, 400, 320
        fb_w, fb_h = 460, 400
        doc_h = 1280
        # Full deterministic RGBA document
        doc = bytearray(vp_w * doc_h * 4)
        for y in range(doc_h):
            r = (y * 3) & 0xFF
            g = ((y // 16) * 29) & 0xFF
            b = (255 - (y % 256)) & 0xFF
            row = bytes([r, g, b, 255]) * vp_w
            doc[y * vp_w * 4 : (y + 1) * vp_w * 4] = row

        def render_stripe(_idx: int, doc_y0: int, w: int, h: int) -> bytes:
            return bytes(doc[doc_y0 * w * 4 : (doc_y0 + h) * w * 4])

        for keep_screens, storage_cap in [(3, 320_000_000), (0, 2_500_000)]:
            caps = kittyops.Caps(shm=False, storage_bytes=storage_cap)
            term = KittyReferenceTerminal(fb_w, fb_h, cell_w=10, cell_h=20, storage_bytes=storage_cap)
            with kittyops.Encoder(zlib_level=3) as enc:
                with kittyops.StripeLayer(
                    (vp_x, vp_y, vp_w, vp_h), (10, 20), stripe_px=128, keep_screens=keep_screens, bpp=4
                ) as layer:
                    for scroll_y in [0, 37, 192, 512, 880, 192, 0]:
                        apc, st = layer.present(enc, scroll_y, doc_h, render_stripe, caps)
                        term.feed(apc)
                        got = term.composite_rgba()
                        # Check every single pixel inside viewport matches doc[scroll_y : scroll_y + vp_h]
                        for row in range(vp_h):
                            g_off = ((vp_y + row) * fb_w + vp_x) * 4
                            d_off = (scroll_y + row) * vp_w * 4
                            self.assertEqual(
                                got[g_off : g_off + vp_w * 4],
                                doc[d_off : d_off + vp_w * 4],
                                f"StripeLayer mismatch keep={keep_screens} scroll_y={scroll_y} row={row}",
                            )
                    if keep_screens == 3:
                        # Last scroll back to 0 must have been a 0-byte upload cache hit
                        self.assertEqual(st.uploaded_stripes, 0)
                        self.assertEqual(st.raw_bytes, 0)

    def test_z_patch_fallback_ghostty_13_pixel_exact(self) -> None:
        w, h = 320, 240
        caps = kittyops.Caps(
            frame_edit=False,
            z_index_patches=True,
            deletes_before_replace=True,
            placeholders=False,
            cell_w=10,
            cell_h=20,
            storage_bytes=320_000_000,
        )
        term = KittyReferenceTerminal(w, h, cell_w=10, cell_h=20, storage_bytes=caps.storage_bytes)
        with kittyops.Encoder(zlib_level=3) as enc:
            f0 = bytearray(w * h * 3)
            f1 = bytearray(f0)
            for y in range(45, 75):
                f1[(y * w + 25) * 3 : (y * w + 65) * 3] = b"\xe0\x40\x30" * 40
            f2 = bytearray(f1)
            for y in range(40, 82):
                f2[(y * w + 20) * 3 : (y * w + 76) * 3] = b"\x20\xc0\xe0" * 56
            f3 = bytearray(f2)
            for y in range(150, 190):
                f3[(y * w + 200) * 3 : (y * w + 260) * 3] = b"\x90\xff\x40" * 60

            for prev, curr, expect_mode in [
                (None, bytes(f0), kittyops.KOPS_MODE_FULL_DIRECT),
                (bytes(f0), bytes(f1), kittyops.KOPS_MODE_Z_PATCH),
                (bytes(f1), bytes(f2), kittyops.KOPS_MODE_Z_PATCH),
                (bytes(f2), bytes(f3), kittyops.KOPS_MODE_Z_PATCH),
            ]:
                apc, st = enc.encode_frame(10, prev, curr, w, h, 3, caps)
                self.assertEqual(st.mode, expect_mode)
                term.feed(apc)
                self.assertEqual(term.composite_rgba(), _rgb_to_rgba(curr, w, h))

    def test_tmux_and_chunk_limits_pixel_exact(self) -> None:
        w, h = 480, 320
        f0 = _draw_textured_frame(w, h, 0, 0)
        f1 = bytearray(f0)
        for y in range(20, 60):
            f1[(y * w + 20) * 3 : (y * w + 70) * 3] = b"\xff\x10\x20" * 50
        for y in range(220, 260):
            f1[(y * w + 380) * 3 : (y * w + 430) * 3] = b"\x10\xff\x80" * 50

        # Kitty 256 KiB chunk cap + tmux DCS passthrough + N=1 transient
        caps = kittyops.Caps(
            max_escape_bytes=65536,
            placeholders=False,
            tmux_passthrough=True,
            transient_images=True,
            temp_file=False,
        )
        term = KittyReferenceTerminal(w, h, max_escape_bytes=65536 + 512, expect_tmux=True)
        with kittyops.Encoder(zlib_level=3) as enc:
            apc0, _ = enc.encode_frame(3, None, f0, w, h, 3, caps)
            term.feed(apc0)
            self.assertEqual(term.composite_rgba(), _rgb_to_rgba(f0, w, h))

            apc1, st1 = enc.encode_frame(3, f0, bytes(f1), w, h, 3, caps)
            self.assertEqual(st1.rect_count, 1)  # single-edit coalesce under tmux
            term.feed(apc1)
            self.assertEqual(term.composite_rgba(), _rgb_to_rgba(bytes(f1), w, h))


if __name__ == "__main__":
    unittest.main()
