import subprocess
import tempfile
import unittest
from pathlib import Path


class DrawingPolicyTest(unittest.TestCase):
    def test_drawing_host_cpp23(self):
        source = Path(__file__).with_suffix('.cc')
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'test_drawing'
            subprocess.run([
                'g++', '-std=c++23', '-Wall', '-Wextra', '-Werror',
                '-I', source.parents[2] / 'main', source, '-o', binary,
            ], check=True)
            subprocess.run([binary], check=True)
