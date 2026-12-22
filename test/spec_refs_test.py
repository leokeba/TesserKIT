#!/usr/bin/env python3
"""scanned_files()'s fallback, when `git ls-files` cannot run.

Outside a git checkout (a source archive, or a worktree whose gitdir the
gcc:14 container's /src mount does not include) scanned_files() falls back
to rglob over the scanned directories. That fallback must still stay out of
generated directories -- examples' managed_components and build dirs --
whose specs cite their own sections, while keeping the repository's own
files, so a real broken reference in src/ is still reported.

  python3 test/spec_refs_test.py [-v]
"""
import contextlib
import importlib.util
import io
import os
import tempfile
import unittest
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("spec_refs", os.path.join(HERE, "spec_refs.py"))
spec_refs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(spec_refs)


def fake_root(d, broken_src=False):
    """A checkout-shaped tree with no .git, so `git ls-files` fails and
    scanned_files() takes the fallback."""
    root = Path(d)
    # The broken refs are built, not written: this file is itself scanned by
    # spec_refs, and a literal broken reference here would fail that check.
    broken = "see §" + "999.9\n"
    for rel, text in (
        ("src/a.cpp", broken if broken_src else "see §1\n"),
        ("README.md", "see §1\n"),
        ("docs/DESIGN.md", "# 1. Top\n"),
        ("examples/idf/full/managed_components/espressif__mdns/README.md", broken),
        ("examples/idf/full/build/generated.h", broken),
    ):
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    return root


class ScannedFilesFallback(unittest.TestCase):
    def test_fallback_skips_managed_components_and_build_dirs(self):
        # Scenario: git cannot list the files (no checkout), so the rglob
        # fallback runs over a tree that has an example's downloaded
        # managed_components and a build directory, beside the repository's
        # own src/ and docs/. The fallback must return the repository's own
        # files only: the generated directories' dependency specs are not
        # this repository's references, but src/a.cpp's still are.
        with tempfile.TemporaryDirectory() as d:
            root = fake_root(d)
            saved = spec_refs.ROOT
            spec_refs.ROOT = root
            try:
                files = spec_refs.scanned_files()
            finally:
                spec_refs.ROOT = saved
        rels = sorted(str(p.relative_to(root)) for p in files)
        self.assertEqual(rels, ["README.md", "docs/DESIGN.md", "src/a.cpp"])

    def test_fallback_main_still_fails_on_real_broken_ref(self):
        # Scenario: git cannot list the files, so the rglob fallback runs
        # over a tree whose managed_components and build directories cite
        # broken section refs (dependency specs, not this repository's) and
        # whose own src/a.cpp cites one too. main() must still exit 1 and
        # name src/a.cpp's reference: skipping generated directories must
        # not silence the repository's own broken references.
        with tempfile.TemporaryDirectory() as d:
            root = fake_root(d, broken_src=True)
            saved_root, saved_design = spec_refs.ROOT, spec_refs.DESIGN
            spec_refs.ROOT, spec_refs.DESIGN = root, root / "docs" / "DESIGN.md"
            try:
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    rc = spec_refs.main()
            finally:
                spec_refs.ROOT, spec_refs.DESIGN = saved_root, saved_design
        self.assertEqual(rc, 1, out.getvalue())
        self.assertIn("src/a.cpp:1: section 999.9", out.getvalue())
        self.assertNotIn("managed_components", out.getvalue())
        self.assertNotIn("build/generated.h", out.getvalue())


if __name__ == "__main__":
    unittest.main()
