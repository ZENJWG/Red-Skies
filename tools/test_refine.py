"""Run with python -B tools/test_refine.py."""
from pathlib import Path
import tempfile
import unittest
import numpy as np
from PIL import Image
import refine


class RefinementTests(unittest.TestCase):
    def test_tiles_stages_alpha(self):
        rng = np.random.default_rng(8)
        src = rng.integers(0, 256, (205, 411, 4), dtype=np.uint8)
        image = Image.fromarray(src)
        clean = refine.infer(image, lambda batch: 1 - batch)
        result = refine.infer(clean, lambda batch: batch.repeat(2, 2).repeat(2, 3))
        expected = (255 - src[:, :, :3]).repeat(2, 0).repeat(2, 1)
        np.testing.assert_array_equal(np.asarray(result)[:, :, :3], expected)
        np.testing.assert_array_equal(result.getchannel('A'),
            image.getchannel('A').resize(result.size, Image.Resampling.LANCZOS))

    def test_bad_model(self):
        with self.assertRaises(ValueError):
            refine.infer(Image.new('RGB', (1, 2)), lambda x: x[:, :1])

    def test_onnx(self):
        # Minimal dynamic Identity graph. Only short protobuf fields are needed.
        def field(number, value):
            return bytes([8*number+2, len(value)]) + value

        def tensor(name):
            dims = b''.join(field(1, field(2, bytes([d]))) for d in b'NCHW')
            typ = field(1, bytes([8, 1]) + field(2, dims))
            return field(1, name) + field(2, typ)

        node = field(1, b'x') + field(2, b'y') + field(4, b'Identity')
        graph = field(1, node) + field(2, b'test') + field(11, tensor(b'x')) + field(12, tensor(b'y'))
        with tempfile.TemporaryDirectory(dir='.') as folder:
            path = Path(folder) / 'identity.onnx'
            path.write_bytes(bytes([8, 8]) + field(7, graph) + field(8, bytes([16, 13])))
            src = Image.new('RGB', (257, 39), (2, 134, 240))
            self.assertEqual(refine.infer(src, refine.model(path)).tobytes(), src.tobytes())


if __name__ == '__main__':
    unittest.main()
