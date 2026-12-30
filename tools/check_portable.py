"""Check that a release ./bpython runs on a clean host and finds its stdlib.

    python3.12 tools/check_portable.py -v

The clean-host tests hide every library that is not part of the system. On
macOS they use sandbox-exec. On Linux they build a small root with only the C
library and enter it with unshare or passwordless sudo, or skip if neither works.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
BINARY = REPO / "bpython"
STDLIB = REPO / "stdlib"
MAC = sys.platform == "darwin"
# Modules whose library may be missing on a clean host.
OPTIONAL = {"_ssl", "_hashlib"} if MAC else {
    "_ssl", "_hashlib", "_lzma", "_bz2", "_curses", "_curses_panel",
    "_sqlite3", "pyexpat", "zlib"}
WRAPPED = {"_ssl", "_hashlib", "_lzma", "_bz2", "_curses", "_curses_panel",
           "_sqlite3", "pyexpat", "zlib"}
ALGOS = ("md5 sha1 sha224 sha256 sha384 sha512 sha3_224 sha3_256 sha3_384 "
         "sha3_512 blake2b blake2s shake_128 shake_256").split()

PROBE = f"""
import json, importlib, hashlib
out = {{"missing": {{}}, "digests": {{}}}}
for name in {sorted(WRAPPED)!r}:
    try:
        importlib.import_module(name)
    except ModuleNotFoundError as e:
        out["missing"][name] = [e.name, str(e)]
data = bytes(range(256)) * 5
for name in {ALGOS!r}:
    h = hashlib.new(name)
    h.update(data[:77])
    h.copy().update(b"unrelated")
    h.update(data[77:])
    out["digests"][name] = h.hexdigest(*([200] if "shake" in name else []))
import asyncio, http.client, random, shutil, tarfile, tempfile, unittest, uuid, zipfile
random.seed("text")
out["random"] = random.random()
print(json.dumps(out))
"""


def clean_env(**extra):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("PYTHON", "BPYTHON", "VIRTUAL_ENV", "BEXT_"))}
    env["PYTHONNOUSERSITE"] = "1"
    env.update({k: str(v) for k, v in extra.items()})
    return env


def digests():
    data = bytes(range(256)) * 5
    return {n: hashlib.new(n, data).hexdigest(*([200] if "shake" in n else []))
            for n in ALGOS}


class LoadCommands(unittest.TestCase):
    def test_only_system_libraries(self):
        if MAC:
            text = subprocess.check_output(["otool", "-L", BINARY], text=True)
            libs = re.findall(r"^\t(\S+)", text, re.M)
            bad = [x for x in libs if not x.startswith(("/usr/lib/", "/System/"))]
            commands = subprocess.check_output(["otool", "-l", BINARY], text=True)
            self.assertNotIn("LC_RPATH", commands)
        else:
            text = subprocess.check_output(["readelf", "-d", BINARY], text=True)
            libs = re.findall(r"\(NEEDED\).*\[(.*)\]", text)
            glibc = r"(lib(c|m|dl|pthread|rt)\.so\.\d+|ld-linux.*|libgcc_s\.so\.1)"
            bad = [x for x in libs if not re.fullmatch(glibc, x)]
            self.assertNotRegex(text, r"\((RPATH|RUNPATH)\)")
            text = subprocess.check_output(["objdump", "-T", BINARY], text=True)
            need = max(tuple(map(int, v.split("."))) for v in
                       re.findall(r"GLIBC_([0-9.]+)", text))
            self.assertLessEqual(need, (2, 36))
        self.assertTrue(libs)
        self.assertEqual(bad, [])


class Layouts(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def binary(self, path):
        path = self.root / path
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(BINARY, path)
        return path

    def stdlib(self, path):
        path = self.root / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.symlink_to(STDLIB)
        return path

    def link(self, path, target):
        path = self.root / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.symlink_to(target)
        return path

    def found(self, exe, *flags, **env):
        code = "import sys; print(getattr(sys, '_stdlib_dir', ''))"
        proc = subprocess.run([exe, *flags, "-c", code], env=clean_env(**env),
                              cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return Path(proc.stdout.strip())

    def test_installed_prefix(self):
        exe = self.binary("prefix/bin/bpython")
        lib = self.stdlib("prefix/share/bloodtools/bpython/stdlib")
        self.assertEqual(self.found(exe), lib)
        self.assertEqual(self.found(self.link("other/bpython", exe)), lib)
        self.assertEqual(self.found("bpython", PATH=exe.parent), lib)

    def test_beside_binary(self):
        exe = self.binary("cache/0123456789ab/bpython")
        lib = self.stdlib("cache/0123456789ab/stdlib")
        self.assertEqual(self.found(exe), lib)
        self.assertEqual(self.found(self.link("prefix/bin/bpython", exe)), lib)

    def test_above_binary(self):
        exe = self.binary("prefix/.bloodtools-bin/bpython")
        lib = self.stdlib("prefix/stdlib")
        self.assertEqual(self.found(exe), lib)

    def test_library_beside_a_link(self):
        """The binary is in a store with no library; the links lead to one."""
        exe = self.binary("store/bpython-1")
        lib = self.stdlib("prefix/share/bloodtools/bpython/stdlib")
        hop = self.link("prefix/bin/bpython", os.path.relpath(exe, self.root / "prefix/bin"))
        self.assertEqual(self.found(hop), lib)
        self.assertEqual(self.found(self.link("home/bpython", hop)), lib)
        self.assertEqual(self.found("bpython", PATH=hop.parent), lib)

    def test_environment(self):
        exe = self.binary("cache/bpython")
        lib = self.stdlib("cache/stdlib")
        forced = self.stdlib("forced")
        self.assertEqual(self.found(exe, BPYTHON_STDLIB=forced), forced)
        self.assertEqual(self.found(exe, "-I", BPYTHON_STDLIB=self.root / "absent"), lib)
        for flag in ("-E", "-I"):
            self.assertEqual(self.found(exe, flag, BPYTHON_STDLIB=forced), lib)

    def test_copied_venv(self):
        home = self.binary("prefix/bin/bpython").parent
        lib = self.stdlib("prefix/share/bloodtools/bpython/stdlib")
        exe = self.binary("env/bin/python")
        (self.root / "env/pyvenv.cfg").write_text(f"home = {home}\n")
        self.assertEqual(self.found(exe), lib)

    def test_working_directory_is_not_trusted(self):
        exe = self.binary("bin/bpython")
        lib = self.root / "stdlib-elsewhere"
        work = self.root / "work"
        (work / "stdlib").mkdir(parents=True)
        (work / "stdlib/os.py").write_text("raise SystemExit('planted')\n")
        lib.symlink_to(STDLIB)
        proc = subprocess.run([exe, "-c", "import os, sys; print(sys._stdlib_dir)"],
                              env=clean_env(BPYTHON_STDLIB=lib), cwd=work,
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.stdout.strip(), str(lib), proc.stderr)
        proc = subprocess.run([exe, "-S", "-c", "import sys; print(sys.path)"],
                              env=clean_env(), cwd=work, capture_output=True,
                              text=True, timeout=30)
        self.assertNotIn(str(work / "stdlib"), proc.stdout + proc.stderr)


class CleanHost(unittest.TestCase):
    """Runs a copied binary with a copied stdlib that has no stdlib/test."""

    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name).resolve()
        cls.home = cls.root / "app"
        cls.home.mkdir()
        shutil.copy2(BINARY, cls.home)
        shutil.copytree(STDLIB, cls.home / "stdlib", symlinks=True,
                        ignore=lambda d, names: {"test"} if Path(d) == STDLIB else ())
        exe = str(cls.home / "bpython")
        if MAC:
            hide = "".join(f'(subpath "{p}")' for p in
                           ("/opt/homebrew", "/usr/local", "/opt/local", str(REPO)))
            profile = f"(version 1)(allow default)(deny file-read* {hide})"
            cls.command = ["/usr/bin/sandbox-exec", "-p", profile, exe]
            return
        text = subprocess.check_output(["ldd", exe], text=True)
        for lib in re.findall(r"(/\S+) \(0x", text):
            dest = cls.root / lib.lstrip("/")
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(lib, dest)
        for name in ("tmp", "dev", "proc"):
            (cls.root / name).mkdir()
        inside = [str(cls.root), "/app/bpython"]
        for command in (["unshare", "-r", "chroot"], ["sudo", "-n", "chroot"]):
            probe = subprocess.run([*command, *inside, "--version"], capture_output=True)
            if probe.returncode == 0 or b"error while loading" in probe.stderr:
                cls.command = [*command, *inside]
                return
        raise unittest.SkipTest("needs user namespaces or passwordless sudo")

    def run_clean(self, *args):
        env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "PYTHONDONTWRITEBYTECODE": "1",
               "BPYTHON_NO_BYTECODE_CACHE": "1", "HOME": "/tmp", "TMPDIR": "/tmp"}
        proc = subprocess.run([*self.command, *args], env=env, cwd="/",
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return proc.stdout

    def test_starts(self):
        self.assertEqual(self.run_clean("--version"), "Python 3.12.12\n")
        self.assertIn("[Blood ", self.run_clean("-VV"))

    def test_missing_libraries_only_disable_their_modules(self):
        out = json.loads(self.run_clean("-c", PROBE))
        self.assertEqual(set(out["missing"]), OPTIONAL)
        for module, (name, text) in out["missing"].items():
            self.assertEqual(name, module)
            self.assertRegex(text, rf"^No module named '{module}' \(.* was not found")
        self.assertEqual(out["digests"], digests())
        code = "import random; random.seed('text'); print(random.random())"
        want = subprocess.check_output([sys.executable, "-c", code], text=True)
        self.assertEqual(out["random"], float(want))

    def test_missing_types_do_not_crash(self):
        """The types exist without their module and must stay safe to call."""
        code = """
import sys
def walk(t, seen):
    for s in type.__subclasses__(t):
        if s not in seen:
            seen.add(s)
            walk(s, seen)
    return seen
assert not {'_ssl', '_hashlib'} & set(sys.modules)
wanted = ('_ssl', '_lzma', '_bz2', 'zlib', '_sqlite3', 'sqlite3', '_hashlib', 'pyexpat', '_curses')
n = 0
for t in walk(object, set()):
    if t.__module__ in wanted:
        for args in ((), (16,), (':memory:',)):
            try:
                t(*args)
            except Exception:
                pass
            n += 1
print(n)
"""
        self.assertGreater(int(self.run_clean("-c", code)), 60)


class PresentLibraries(unittest.TestCase):
    def test_wrapped_modules_work(self):
        proc = subprocess.run([BINARY, "-c", PROBE], env=clean_env(),
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        out = json.loads(proc.stdout)
        self.assertEqual(out["missing"], {})
        self.assertEqual(out["digests"], digests())


if __name__ == "__main__":
    unittest.main()
