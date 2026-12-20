#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Launcher status with the two supported release optimization levels."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "launcher"))
import launcher as ui


class ReadinessTest(unittest.TestCase):
    def test_generated_modules(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            ppc = work / "GUPE8P/ppc"
            ppc.mkdir(parents=True)
            with patch.object(ui, "WORK", work), \
                 patch.object(ui, "find_core", return_value=(ppc / "GUPE8P.so", "lift")), \
                 patch.object(ui, "find_eop", return_value=None):
                for opt, ready in (("O2", True), ("O3", True), ("O0", False)):
                    (ppc / "result.json").write_text(json.dumps({"optimization": opt}))
                    self.assertEqual(ui.status(ui.DEFAULTS)["game"][0], ready)


if __name__ == "__main__":
    unittest.main()
