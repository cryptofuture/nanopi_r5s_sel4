import importlib.util
import unittest
from importlib.machinery import SourceFileLoader
from pathlib import Path

_SCRIPT = Path(__file__).resolve().parents[1] / 'scripts' / 'test-sustained-download'
_loader = SourceFileLoader('test_sustained_download', str(_SCRIPT))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
_mod = importlib.util.module_from_spec(_spec)
_loader.exec_module(_mod)


class Analyze(unittest.TestCase):
    def test_flags_mid_transfer_collapse(self):
        samples = [
            {'t': 1, 'bytes': 1_000_000, 'percent': 5, 'Mbps': 100.0},
            {'t': 2, 'bytes': 2_000_000, 'percent': 10, 'Mbps': 95.0},
            {'t': 3, 'bytes': 3_000_000, 'percent': 15, 'Mbps': 90.0},
            {'t': 4, 'bytes': 3_200_000, 'percent': 18, 'Mbps': 20.0},
            {'t': 5, 'bytes': 3_400_000, 'percent': 22, 'Mbps': 18.0},
            {'t': 6, 'bytes': 3_600_000, 'percent': 26, 'Mbps': 17.0},
            {'t': 7, 'bytes': 3_800_000, 'percent': 30, 'Mbps': 18.0},
            {'t': 8, 'bytes': 4_000_000, 'percent': 34, 'Mbps': 16.0},
        ]
        report = _mod.analyze(samples, 0.5)
        self.assertFalse(report['ok'])
        self.assertEqual(report['collapse_sample'], 3)
        self.assertEqual(report['collapse_percent'], 18)
        self.assertLess(report['late_Mbps'], 0.5 * report['peak_Mbps'])

    def test_accepts_stable_rate(self):
        samples = [
            {'t': i, 'bytes': i * 1000, 'percent': i * 10, 'Mbps': 50.0}
            for i in range(1, 9)
        ]
        report = _mod.analyze(samples, 0.5)
        self.assertTrue(report['ok'])
        self.assertIsNone(report['collapse_sample'])


if __name__ == '__main__':
    unittest.main()
