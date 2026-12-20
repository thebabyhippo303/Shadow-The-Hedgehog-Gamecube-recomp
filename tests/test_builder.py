#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the cached-source builder without a disc, a game or a network."""
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import make_core as build
import psfast


class BuildTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name) / "work with spaces"
        self.out = self.work / "DEMO00" / "ppc"
        self.src = self.out / "source"
        (self.src / "funcs").mkdir(parents=True)
        self.unit = self.src / "module.c"
        self.unit.write_text(
            "#ifndef NIMBUS_NO_FASTMEM\n#error expected checked memory\n#endif\n"
            "int nimbus_get_module(void) { return 1; }\n", encoding="ascii")
        self.plan = dict(flags=["-fPIC", "-DNIMBUS_NO_FASTMEM"], units=["module.c"], exports=["nimbus_get_module"])
        (self.out / "result.json").write_text('{"metrics":{"functions":1}}')

    def test_staging_cannot_erase_inputs_or_another_output(self):
        before = self.unit.read_bytes()
        for dest in (self.src, self.src / "inside", self.out):
            with self.assertRaises((FileExistsError, ValueError)):
                psfast.stage_tree(self.src, dest)
        stage = self.work / "stage"
        psfast.stage_tree(self.src, stage)
        with self.assertRaises(FileExistsError):
            psfast.stage_tree(self.src, stage)
        self.assertEqual(self.unit.read_bytes(), before)
        self.assertEqual((stage / "module.c").read_bytes(), before)

    @unittest.skipUnless(sys.platform.startswith("linux") and (shutil.which("clang-20") or shutil.which("clang")), "Linux with Clang")
    def test_default_flags_and_failed_rebuild_preserve_core(self):
        opts = {build.WORK_ENV: str(self.work), build.OPT_ENV: "",
                "CC": (shutil.which("clang-20") or shutil.which("clang")), "JOBS": "1"}
        def stamp(source, stage, **flags):
            with (stage / "module.c").open("a") as out:
                out.write('const char nimbus_core_build_id_v1[] = "' + 'a' * 64 + '";\n')
            return "a" * 64

        with patch.object(build.kami, "image_stamper", return_value=stamp), \
             patch.dict(os.environ, opts), \
             patch.object(build, "locate_profile_dir", return_value=self.work), \
             patch.multiple(build.discmod, import_disc=lambda _: "fixture", game_id=lambda _: "DEMO00",
                            check=lambda _: (True, "verified")):
            os.environ.pop(build.FASTMEM_ENV, None)
            plan = self.src / "build.json"
            plan.write_text(json.dumps(self.plan))
            self.assertEqual(build.main(["fixture"]), 0)
            module = self.out / "native/DEMO00.so"
            before = module.read_bytes()
            result = json.loads((self.out / "result.json").read_text())
            self.assertEqual(result["optimization"], "O3")
            self.assertFalse(result["fastmem"])
            self.assertEqual(result["core_build_ids"], {"main": "a" * 64})
            self.assertEqual(result["module_sha256"], build.sha256_file(module))
            self.unit.write_text("int only_in_new_build(void) { return 0; }\n", encoding="ascii")
            with self.assertRaisesRegex(RuntimeError, "missing required export"):
                build.main(["fixture"])
            self.assertEqual(module.read_bytes(), before)
            self.assertEqual(json.loads((self.out / "result.json").read_text()), result)


if __name__ == "__main__":
    unittest.main()
