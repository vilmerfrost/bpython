"""Run with python3.12 after building ./bpython. No network or pip needed."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


BINARY = Path(__file__).resolve().parents[1] / "bpython"


def packages(root, name=".venv", version="3.12", label="local"):
    site = root / name / "lib" / ("python" + version) / "site-packages"
    package = site / "project_probe"
    package.mkdir(parents=True)
    (package / "__init__.py").write_text("from .origin import source\n")
    (package / "origin.py").write_text(f"source = {label!r}\n")
    return site


class ProjectSite(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        (self.root / ".git").mkdir()
        self.cwd = self.root
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("PYTHON", "BPYTHON", "VIRTUAL_ENV", "BEXT_PATH"))}
        self.env["PYTHONNOUSERSITE"] = "1"

    def run_code(self, code, *flags, script=None, exe=BINARY):
        if script:
            script.write_text(code)
            args = [script]
        else:
            args = ["-c", code]
        proc = subprocess.run([exe, *flags, *args], env=self.env, cwd=self.cwd,
                              capture_output=True, text=True, timeout=15)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return proc.stdout.strip()

    def source(self, *flags):
        return self.run_code("import project_probe; print(project_probe.source)", *flags)

    def test_active_overrides_local_even_when_stale(self):
        packages(self.root)
        packages(self.root, "active env", "3.11", "active")
        self.env["VIRTUAL_ENV"] = "active env"
        self.assertEqual(self.source(), "active")
        self.env["VIRTUAL_ENV"] = "absent"
        self.assert_hidden()

    def test_local_versions_and_git_boundary(self):
        packages(self.root, "venv", label="plain")
        self.assertEqual(self.source(), "plain")
        for version in ("3.9", "3.10", "3.14t", "2.7"):
            packages(self.root, version=version, label=version)
        self.assertEqual(self.source(), "3.10")
        packages(self.root, version="3.13", label="newest")
        packages(self.root)
        self.assertEqual(self.source(), "local")
        self.cwd = self.root / "sub" / "dir"
        self.cwd.mkdir(parents=True)
        self.assertEqual(self.source(), "local")
        (self.cwd.parent / ".git").write_text("gitdir: elsewhere\n")
        self.assert_hidden()

    def test_pth_is_sorted_deduplicated_and_never_executed(self):
        site = packages(self.root)
        src = self.root / "editable src"
        src.mkdir()
        (src / "editable.py").write_text("value = 42\n")
        (site / "other").mkdir()
        (site / "z.pth").write_text("other\n", encoding="utf-8-sig")
        (site / "a.pth").write_bytes(
            b"# comment\r\n\r\nmissing\nimport sys; sys.exit(7)\n"
            b"import\tsys; sys.exit(8)\n../../../../editable src\r\n"
            + os.fsencode(src) + b"\n.\na.pth\n")
        (site / ".hidden.pth").write_text("other\n")
        os.mkfifo(site / "pipe.pth")
        self.assertEqual(self.run_code(
            f"import sys, editable; print(editable.value, sys.path.count({str(src)!r}), "
            f"sys.path[-3:] == {[str(site), str(src), str(site / 'other')]!r})"),
            "42 1 True")

    def assert_hidden(self, *flags, exe=BINARY):
        self.assertEqual(self.run_code(
            "import importlib.util; print(importlib.util.find_spec('project_probe'))",
            *flags, exe=exe), "None")

    def test_isolation(self):
        packages(self.root)
        self.assert_hidden("-P")
        for active in (False, True):
            if active:
                self.env["VIRTUAL_ENV"] = str(self.root / ".venv")
            for flag in ("-S", "-I", "-E"):
                with self.subTest(active=active, flag=flag):
                    self.assert_hidden(flag)
            self.env["BPYTHON_NO_VENV"] = "1"
            self.assert_hidden()
            del self.env["BPYTHON_NO_VENV"]

    def test_underpth_is_authoritative(self):
        packages(self.root)
        exe = self.root / "interp"
        exe.symlink_to(BINARY)
        (self.root / "interp._pth").write_text(f"{BINARY.parent / 'stdlib'}\nimport site\n")
        self.assert_hidden(exe=exe)
        self.assertEqual(self.run_code("import sys; print(sys.flags.no_site)", "-S", exe=exe), "1")

    def test_explicit_path_script_stdlib_and_packages(self):
        site = packages(self.root)
        script = self.root / "scripts" / "run.py"
        script.parent.mkdir()
        extra = self.root / "extra"
        extra.mkdir()
        for folder in (script.parent, extra):
            (folder / "priority.py").write_text(f"name = {folder.name!r}\n")
        self.env["PYTHONPATH"] = "extra:extra"
        self.assertEqual(self.run_code(
            "import priority, sys, project_probe; print(priority.name, "
            f"sys.path.index({str(extra)!r}) < sys.path.index({str(script.parent)!r}) "
            f"< sys.path.index(sys._stdlib_dir) < sys.path.index({str(site)!r}))",
            script=script), "extra True")
        self.assertEqual(self.run_code("import priority; print(priority.name)", "-S",
                                       script=script), "extra")
        self.env["PYTHONPATH"] = str(site)
        self.assertEqual(self.source("-S"), "local")
        self.assert_hidden("-I")


if __name__ == "__main__":
    unittest.main()
