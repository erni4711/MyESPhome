import shutil
import subprocess
import tempfile
import unittest
import random
from pathlib import Path

try:
    from PIL import Image, ImageDraw
except ImportError:
    Image = None


@unittest.skipUnless(Image is not None and shutil.which("g++"), "Pillow and g++ required")
class GalleryGifDecoderTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.directory = Path(cls.temp.name)
        cls.executable = cls.directory / "gif_decoder"
        subprocess.run(
            ["g++", "-std=c++17", "-O2", "-x", "c++",
             str(Path(__file__).with_name("gallery_gif_decoder_test.txt")),
             "-o", str(cls.executable)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_decoder(self, data):
        image = self.directory / "input.gif"
        output = self.directory / "frames.raw"
        image.write_bytes(data)
        result = subprocess.run(
            [str(self.executable), str(image), str(output)],
            capture_output=True, text=True,
        )
        return result, output.read_bytes() if output.exists() else b""

    def test_compositing_timing_and_loop(self):
        for disposal in ([1, 2, 1, 1], [1, 3, 1, 1]):
            for transparent in (False, True):
                with self.subTest(disposal=disposal, transparent=transparent):
                    frames = []
                    for rectangle, color in (
                        ((0, 0, 9, 9), "red"),
                        ((1, 1, 4, 4), "green"),
                        ((5, 5, 8, 8), "blue"),
                        ((1, 5, 3, 8), "yellow"),
                    ):
                        mode = "RGBA" if transparent else "RGB"
                        background = (0, 0, 0, 0) if transparent else "red"
                        frame = Image.new(mode, (10, 10), background)
                        ImageDraw.Draw(frame).rectangle(rectangle, fill=color)
                        frames.append(frame)
                    path = self.directory / "fixture.gif"
                    options = {"transparency": 0} if transparent else {}
                    frames[0].save(
                        path, save_all=True, append_images=frames[1:],
                        disposal=disposal, duration=[100, 80, 40, 120],
                        loop=0, optimize=True, **options,
                    )
                    result, raw = self.run_decoder(path.read_bytes())
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(
                        [int(line.split()[2]) for line in result.stdout.splitlines()],
                        [100, 80, 40, 120] * 2,
                    )
                    with Image.open(path) as reference:
                        stride = 10 * 10 * 4
                        for index in range(reference.n_frames * 2):
                            reference.seek(index % reference.n_frames)
                            expected = reference.convert("RGBA").tobytes()
                            actual = raw[index * stride:(index + 1) * stride]
                            self.assertEqual(len(actual), stride)
                            for offset in range(0, stride, 4):
                                self.assertEqual(actual[offset + 3], expected[offset + 3])
                                if expected[offset + 3]:
                                    self.assertEqual(actual[offset:offset + 3],
                                                     expected[offset:offset + 3])

    def test_rejects_truncated_and_oversized_images(self):
        path = self.directory / "fixture.gif"
        Image.new("RGB", (4, 4), "red").save(path)
        data = path.read_bytes()
        for invalid in (data[:-1], data[:12], data[:6] + b"\xff\xff\xff\xff" + data[10:]):
            with self.subTest(length=len(invalid)):
                result, _ = self.run_decoder(invalid)
                self.assertEqual(result.returncode, 3)

    def test_repeat_metadata(self):
        path = self.directory / "fixture.gif"
        for loop, expected in ((None, -1), (0, 0), (3, 3)):
            with self.subTest(loop=loop):
                options = {} if loop is None else {"loop": loop}
                Image.new("RGB", (4, 4), "red").save(path, **options)
                result, _ = self.run_decoder(path.read_bytes())
                self.assertEqual(result.returncode, 0)
                self.assertEqual(result.stderr.strip(), f"repeats={expected}")

    def test_image_dispatch_never_sends_gif_to_jpeg(self):
        source = Path(__file__).parent.parent / "tiles_lvgl.cpp"
        text = source.read_text(encoding="utf-8")
        start = text.index("bool display_image_from_memory(")
        end = text.index("\nvoid process_one_ha_camera_frame()", start)
        harness = Path(__file__).with_name("gallery_image_dispatch_test.txt")
        combined = harness.read_text(encoding="utf-8").replace(
            "// FUNCTION_UNDER_TEST", text[start:end]
        )
        test_source = self.directory / "dispatch.cpp"
        test_source.write_text(combined, encoding="utf-8")
        for target, flags in (
            ("p4", ["-DSOC_JPEG_DECODE_SUPPORTED=1"]),
            ("s3", ["-DSOC_JPEG_DECODE_SUPPORTED=0", "-DCONFIG_IDF_TARGET_ESP32S3"]),
        ):
            with self.subTest(target=target):
                executable = self.directory / f"dispatch-{target}"
                subprocess.run(
                    ["g++", "-std=c++17", *flags, str(test_source),
                     "-o", str(executable)], check=True,
                )
                subprocess.run([str(executable)], check=True)

    def test_optimized_frames_and_first_frame_disposal(self):
        rng = random.Random(67)
        path = self.directory / "fixture.gif"
        for case in range(11):
            transparent = bool(case % 2)
            frames, disposals = [], []
            for _ in range(5):
                background = (0, 0, 0, 0) if transparent else (50, 100, 150, 255)
                frame = Image.new("RGBA", (12, 12), background)
                draw = ImageDraw.Draw(frame)
                for _ in range(2):
                    x, y = rng.randrange(9), rng.randrange(9)
                    color = tuple(rng.randrange(256) for _ in range(3)) + (255,)
                    draw.rectangle((x, y, x + rng.randrange(1, 4),
                                    y + rng.randrange(1, 4)), fill=color)
                frames.append(frame)
                disposals.append(rng.choice([1, 2, 3]))
            options = {"transparency": 0} if transparent else {}
            frames[0].save(
                path, save_all=True, append_images=frames[1:],
                disposal=disposals, duration=[100] * 5, loop=0,
                optimize=True, **options,
            )
            result, raw = self.run_decoder(path.read_bytes())
            self.assertEqual(result.returncode, 0, result.stderr)
            with Image.open(path) as reference:
                stride = 12 * 12 * 4
                for index in range(reference.n_frames):
                    reference.seek(index)
                    expected = reference.convert("RGBA").tobytes()
                    actual = raw[index * stride:(index + 1) * stride]
                    for offset in range(0, stride, 4):
                        self.assertEqual(actual[offset + 3], expected[offset + 3],
                                         (case, index, offset))
                        if expected[offset + 3]:
                            self.assertEqual(actual[offset:offset + 3],
                                             expected[offset:offset + 3],
                                             (case, index, offset))


if __name__ == "__main__":
    unittest.main()
