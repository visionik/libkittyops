import unittest

import kittyops


def _make_pattern(w: int, h: int, scroll_y: int = 0) -> bytes:
    buf = bytearray(w * h * 3)
    for y in range(h):
        sy = (y - scroll_y) & 0xFFFF
        row_off = y * w * 3
        for x in range(w):
            o = row_off + x * 3
            buf[o] = (x * 7 + sy * 13 + (sy // 17) * 53) & 0xFF
            buf[o + 1] = ((x * 11) ^ (sy * 29)) & 0xFF
            buf[o + 2] = ((x // 9) * 37 + sy * 5) & 0xFF
    return bytes(buf)


class TestKittyOpsPython(unittest.TestCase):
    def test_backend_and_pipeline(self) -> None:
        self.assertTrue(len(kittyops.compression_backend()) > 0)
        w, h = 320, 240
        f0 = _make_pattern(w, h, 0)
        f1 = _make_pattern(w, h, 16)
        caps = kittyops.Caps(placeholders=True, allow_scroll_compose=True)

        with kittyops.Encoder(zlib_level=3) as enc:
            apc, st = enc.encode_frame(7, None, f0, w, h, 3, caps)
            self.assertEqual(st.mode, kittyops.KOPS_MODE_FULL_DIRECT)
            self.assertIn(b"\x1b_Ga=t,", apc)

            apc_skip, st_skip = enc.encode_frame(7, f0, f0, w, h, 3, caps)
            self.assertEqual(st_skip.mode, kittyops.KOPS_MODE_SKIP)
            self.assertEqual(apc_skip, b"")

            apc_scr, st_scr = enc.encode_frame(7, f0, f1, w, h, 3, caps)
            self.assertEqual(st_scr.mode, kittyops.KOPS_MODE_SCROLL_COMPOSE)
            self.assertEqual(st_scr.scroll_dy, 16)
            self.assertIn(b"\x1b_Ga=c,i=7,r=1,c=2,", apc_scr)
            self.assertIn(b"\x1b_Ga=a,i=7,c=2,s=1,q=2\x1b\\", apc_scr)
            self.assertLess(st_scr.raw_bytes, len(f0) // 4)

    def test_stripe_layer_and_z_patch(self) -> None:
        caps = kittyops.Caps(shm=False)
        calls = 0

        def render_stripe(idx: int, _doc_y0: int, w: int, h: int) -> bytes:
            nonlocal calls
            calls += 1
            return bytes([(idx * 23 + 17) & 0xFF]) * (w * h * 4)

        with kittyops.Encoder(zlib_level=3) as enc:
            with kittyops.StripeLayer((0, 0, 320, 256), (10, 20), stripe_px=128, keep_screens=2) as layer:
                apc0, st0 = layer.present(enc, 0, 1024, render_stripe, caps)
                self.assertEqual(st0.uploaded_stripes, 2)
                self.assertIn(b"\x1b_Ga=p,i=1000000,", apc0)

                apc1, st1 = layer.present(enc, 192, 1024, render_stripe, caps)
                self.assertEqual(st1.uploaded_stripes, 2)
                self.assertIn(b"a=d,d=i,i=1000000,p=1", apc1)

                apc2, st2 = layer.present(enc, 0, 1024, render_stripe, caps)
                self.assertEqual(st2.uploaded_stripes, 0)
                self.assertEqual(st2.raw_bytes, 0)
                self.assertEqual(calls, 4)

                clr = layer.clear(enc, caps)
                self.assertIn(b"a=d,d=I,i=1000000", clr)


if __name__ == "__main__":
    unittest.main()
