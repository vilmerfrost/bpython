"""Run with python3.12 after building ./bpython. All writes stay in a temp dir."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[1]
EXE = ROOT / "bpython"


class Runtime(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.env = dict(os.environ, XDG_CACHE_HOME=str(self.root / "cache"),
                        BPYTHON_NO_BYTECODE_CACHE="0", BPYTHON_NO_VENV="1")
        for key in ("PYTHONPATH", "PYTHONHOME", "VIRTUAL_ENV", "__PYVENV_LAUNCHER__"):
            self.env.pop(key, None)

    def cli(self, *args, exe=EXE, status=0, stdin=None):
        p = subprocess.run([exe, *args], input=stdin, env=self.env, cwd=self.root,
                           capture_output=True, text=True, timeout=90)
        self.assertEqual(p.returncode, status, p.stderr)
        return p.stderr if status else p.stdout

    def code(self, source, **kw):
        return self.cli("-c", textwrap.dedent(source), **kw)

    def test_zfill_boundary(self):
        self.code("""
            for i in range(100000):
                churn = [(i, j) for j in range(8)]
                assert ''.zfill(8) == '00000000'
                assert ''.zfill(16) == '0' * 16
                assert '-5'.zfill(8) == '-0000005'
        """)

    def test_append(self):
        self.code("""
            import sys
            def append(chunk):
                s = ''
                reused = 0
                for i in range(80000):
                    old = id(s)
                    s += chunk
                    reused += id(s) == old
                assert s == chunk * 80000 and reused > 79000
                alias = s
                s += chunk
                assert alias == chunk * 80000
                assert s == chunk * 80001
            for chunk in ('abcd', 'é', '€', '😀'):
                append(chunk)
            def mixed():
                s = 'x' * 15
                hash(s)
                s = s + 'é'
                assert not s.isascii() and hash(s) == hash('x' * 15 + 'é')
                s += '😀'
                assert s == 'x' * 15 + 'é😀'
                s += s
                assert s == ('x' * 15 + 'é😀') * 2
                t = sys.intern(s)
                s += 'x'
                assert t + 'x' == s
            mixed()
        """)

    def test_venv(self):
        self.cli("-m", "venv", "v1")
        root = self.root / "v1"
        lib = root / "lib/python3.12/site-packages"
        (lib / "local_probe.py").write_text("answer = 42\n")
        self.env["PATH"] = str(root / "bin") + os.pathsep + self.env["PATH"]
        for exe in ("v1/bin/python", "python"):
            self.code("""
                import os, sys, sysconfig, local_probe, pip
                root = os.path.abspath('v1')
                assert sys.executable == root + '/bin/python', sys.executable
                assert sys.prefix == sys.exec_prefix == root != sys.base_prefix
                assert sysconfig.get_path('purelib') == root + '/lib/python3.12/site-packages'
                assert local_probe.answer == 42 and pip.__file__.startswith(root + '/')
            """, exe=exe)

    def test_module_class(self):
        self.code("""
            from types import ModuleType
            class M(ModuleType): pass
            m = ModuleType('probe')
            m.x = 2
            m.__class__ = M
            assert type(m) is M and m.x == 2
            m.__class__ = ModuleType
            try: m.__class__ = dict
            except TypeError: pass
            else: raise AssertionError
        """)
        # `pyclbr` and others read source through `__spec__.loader`, which a
        # start with and without a heap image must both give a module.
        for off in ("", "image"):
            self.env["BPYTHON_OFF"] = off
            self.assertEqual(self.code("""
                import sys, test.support, unittest, pyclbr, json, pkgutil
                base = pyclbr.readmodule("pyclbr")["_ModuleBrowser"].super[0]
                print(type(base).__name__, len(pkgutil.get_data("json", "tool.py")) > 1000)
            """), "Class True\n", off)

    def test_lines(self):
        self.code(r"""
            from pathlib import Path
            p = Path('lines')
            p.write_bytes(b'hello\n' * 50000)
            with p.open() as f:
                assert list(f) == ['hello\n'] * 50000
                assert f.tell() == p.stat().st_size
            data = 'a\r\nb\rc\n' + 'x' * 8190 + '\r\né\n€\n😀'
            p.write_bytes(data.encode())
            for nl in (None, '', '\n', '\r', '\r\n'):
                with p.open(newline=nl) as f, p.open(newline=nl) as ref:
                    assert list(f) == list(iter(ref.readline, ''))
            f = p.open()
            next(f)
            f.close()
            try: next(f)
            except ValueError: pass
            else: raise AssertionError
        """)

    def test_codecs(self):
        self.code(r"""
            for n in (0, 1, 2, 7, 8, 9, 9000, 9001):
                s, b = 'a'*n, b'a'*n
                for args in ((), ('utf-8',), ('UTF8',)):
                    assert s.encode(*args) == b and b.decode(*args) == s
                    assert (s + 'é').encode(*args) == b + b'\xc3\xa9'
                    assert (b + b'\xc3\xa9').decode(*args) == s + 'é'
            assert bytearray(b'abc').decode() == 'abc'
            assert b'a\xff'.decode(errors='replace') == 'a�'
            assert 'abc'.encode('utf-16-le') == b'a\0b\0c\0'
        """)

    def test_dict(self):
        self.code("""
            import gc
            d = dict.fromkeys(range(1000), 1)
            c = d.copy()
            assert d == c and c.__sizeof__() == d.__sizeof__()
            del d[0]
            assert list(d.copy().items()) == list(d.items()) and 0 in c
            for it in (iter(c.items()), reversed(c.items())):
                pair = next(it)
                old = id(pair)
                del pair
                gc.collect()
                held = next(it)
                assert id(held) == old
                saved = tuple(list(held))
                assert next(it) != held and held == saved
            d = {'a': 1, 'b': []}
            it = iter(d.items())
            next(it)
            gc.collect()
            assert gc.is_tracked(next(it))
            c = d.copy()
            c['b'].append(c)
            assert d['b'][0] is c
            assert [(k,v) for k,v in {1:2,3:4}.items()] == [(1,2),(3,4)]
            assert [x for x in (3,2,1)] == [3,2,1]
        """)

    def test_cache(self):
        digest = hashlib.sha256()
        for p in sorted((ROOT / "src/comp").rglob("*.blood")):
            digest.update(p.relative_to(ROOT / "src").as_posix().encode() + b"\0")
            digest.update(p.read_bytes() + b"\0")
        self.assertIn(digest.hexdigest()[:16], (ROOT / "src/gen/build.blood").read_text())
        cache = self.root / "cache/bpython"
        active = cache / "bpyc-v2"
        active.mkdir(parents=True)
        for folder in ("bpyc-v1", "bpyc-v3", "bpyc-vbackup"):
            (cache / folder).mkdir()
            (cache / folder / "entry.bpyc").touch()
        (cache / "bpyc-v0").symlink_to(cache / "bpyc-v3")
        old = active / "old.bpyc"
        old.touch()
        os.utime(old, (1, 1))
        (active / "fresh.bpyc").touch()
        self.code("""
            import os
            for i in range(8192):
                compile(b'#' + b'x' * 1200, f'probe{i}.py', 'exec')
                if not os.path.exists('cache/bpython/bpyc-v1'): break
        """)
        self.assertFalse(old.exists())
        self.assertFalse((cache / "bpyc-v1").exists())
        self.assertTrue((cache / "bpyc-v0").is_symlink())
        for name in ("bpyc-v3/entry.bpyc", "bpyc-vbackup/entry.bpyc", "bpyc-v2/fresh.bpyc"):
            self.assertTrue((cache / name).is_file())

    def test_swap(self):
        self.code("""
            import dis
            for n, stmt in [(2,'a,b=b,a'), (3,'a,b,c=c,a,b')]:
                ops = [(i.opname, i.arg) for i in dis.get_instructions(compile(stmt, 'x', 'exec'))]
                assert ('SWAP',n) in ops and ('BUILD_TUPLE',n) not in ops, ops
            a,b,c = 1,2,3
            a,b,c = c,a,b
            assert (a,b,c) == (3,1,2)
            for flag in (True,False):
                a,b = (c,1) if flag else (c,2)
                assert (a,b) == (2,1 if flag else 2)
            a,*b = (1,2,3)
            assert b == [2,3]
        """)

    def test_tracebacks(self):
        (self.root / "outer.py").write_text("import inner\n")
        for src in ("import missing_probe\n", "raise ValueError('oops')\n"):
            (self.root / "inner.py").write_text(src)
            err = self.cli("outer.py", status=1)
            for needle in ("outer.py", "inner.py"):
                self.assertIn(needle, err)
            self.assertNotIn("<frozen importlib.", err)
            self.assertNotIn("^", err)

    def test_extension(self):
        pkg = self.root / "pkg"
        pkg.mkdir()
        (pkg / "__init__.py").write_text("from . import _core\n")
        for suffix in ("abi3", "cpython-312-test"):
            file = pkg / f"_core.{suffix}.so"
            file.touch()
            err = self.code("import pkg", status=1)
            self.assertIn("CPython C extension", err)
            self.assertIn("python3 or a pure-Python build", err)
            self.assertNotIn("circular import", err)
            file.unlink()
        self.assertIn("circular import", self.code("import pkg", status=1))

    def test_extension_direct_import(self):
        pkg = self.root / "pkg"
        pkg.mkdir()
        (pkg / "__init__.py").write_text("")
        self.assertIn("No module named 'pkg._core'", self.code("import pkg._core", status=1))
        (pkg / "_core.cpython-312-test.so").touch()
        for source in ("import pkg._core", "import pkg._core as c", "from pkg._core import x",
                       "import importlib; importlib.import_module('pkg')\nimport pkg._core"):
            err = self.code(source, status=1)
            self.assertIn("ModuleNotFoundError: 'pkg._core' is a CPython C extension", err)
            self.assertIn("python3 or a pure-Python build", err)
        # A package's own fallback must still see the exception it expects.
        self.assertEqual(self.code("""
            try:
                import pkg._core
            except ModuleNotFoundError as e:
                print(e.name)
            try:
                import pkg._other
            except ModuleNotFoundError as e:
                print(e)
        """), "pkg._core\nNo module named 'pkg._other'\n")

    def test_help_version(self):
        help_text = self.cli("-h")
        for opt in ("-c", "-m", "--btest-worker", "BPYTHON_NO_VENV",
                    "BPYTHON_NO_BYTECODE_CACHE", "BEXT_PATH", "BPYTHON_STDLIB"):
            self.assertIn(opt, help_text)
        version = self.cli("-VV")
        self.assertRegex(version, r"bpython [0-9a-f]{12}\) \[Blood 0\.0\.30\]")
        for args in ("-V -V", "-E -VV", "--version --version", "-V --version", "-VEV", "-VVV",
                     "-VV missing.py"):
            self.assertEqual(self.cli(*args.split()), version, args)
        for args in ("-V", "--version", "-EV", "-E -V", "-Vc pass", "-V missing.py -V"):
            self.assertEqual(self.cli(*args.split()), "Python 3.12.12\n", args)
        for args in ("-V -h", "-h -V"):
            self.assertEqual(self.cli(*args.split()), help_text, args)
        self.assertIn("Unknown option", self.cli("-V", "-Q", status=2))
        self.assertIn(self.code("import sys; print(sys.version)").strip(), version)

    def check_worker_process(self):
        """What one run prints and leaves behind in the process."""
        files = {
            "late": "import os, threading, time\n"
                    "def later():\n"
                    "    time.sleep(0.08)\n"
                    "    os.environ['LATE'] = 'stale'\n"
                    "    os.write(1, b'LEAK')\n"
                    "threading.Thread(target=later, daemon=True).start()\n",
            "look": "import os, threading, time\n"
                    "time.sleep(0.15)\n"
                    "print(os.environ.get('LATE'), threading.active_count())\n",
            "fd": "import os; print(os.open('/dev/null', os.O_RDONLY))\n",
            "state": "import os; os.umask(0o7); os.chdir('/'); os.putenv('PUT', 'x')\n",
            "after": "import os; print(oct(os.umask(0o22)), os.getcwd() != '/', flush=True)\n"
                     "os.system('echo PUT=$PUT; echo err >&2')\n",
            "mixed": "import os, sys\n"
                     "for n, f in (1, sys.stdout), (2, sys.stderr):\n"
                     "    print('a', end='', flush=True, file=f); os.write(n, b'b')\n"
                     "    print('c', end='', flush=True, file=f)\n",
        }
        os.umask(0o22)
        names = ["late", "look", "fd", "fd", "fd", "state", "after", "mixed"]
        requests = []
        for name in names:
            p = self.root / f"{name}.py"
            p.write_text(files[name])
            requests.append({"mode": "exec", "file": str(p)})
        data = "".join(json.dumps(r) + "\n" for r in requests + [{"cmd": "ping"}])
        for off in ("", "reset"):
            for dedicated in ("", "1"):
                with self.subTest(off=off, dedicated=dedicated):
                    self.env.update(BPYTHON_OFF=off, BTEST_WORKER_DEDICATED_FD=dedicated)
                    rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=data).splitlines()]
                    got = dict(zip(names, rows))
                    self.assertTrue(all(r["ok"] for r in rows), rows)
                    self.assertEqual(got["look"]["stdout"], "None 1\n")
                    self.assertEqual([r["stdout"] for r in rows[2:5]], ["3\n"] * 3)
                    self.assertEqual(got["after"]["stdout"], "0o22 True\nPUT=\n")
                    self.assertEqual(got["after"]["stderr"], "err\n")
                    self.assertEqual((got["mixed"]["stdout"], got["mixed"]["stderr"]), ("abc", "abc"))
                    ping = rows[-1]["reset"]
                    self.assertEqual(ping["on"], off == "")
                    self.assertEqual((ping["runs"], ping["replaced"]), (8, 4 + (off == "")), ping)
        del self.env["BPYTHON_OFF"], self.env["BTEST_WORKER_DEDICATED_FD"]

    def test_worker(self):
        self.check_worker_process()
        p = self.root / "test_sample.py"
        p.write_text("import unittest\nclass T(unittest.TestCase):\n"
                     " def test_a(self): pass\n def test_b(self): self.fail()\n")
        requests = [{"mode": "bad"}, {"tests": ["T.test_a"]}, {"tests": ["T.test_b"]},
                    {"tests": ["T.missing"]}, {}, {"tests": "wrong"}]
        data = "".join(json.dumps(dict(r, file=str(p))) + "\n" for r in requests)
        rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=data).splitlines()]
        self.assertEqual(len(rows), len(requests))
        for mode in ("bad", "unittest", "pytest", "exec"):
            self.assertIn(mode, rows[0]["failures"][0]["traceback"])
        self.assertEqual([(r["passed"], r["failed"], r["errors"]) for r in rows],
                         [(0,0,1), (1,0,0), (0,1,0), (0,0,1), (1,1,0), (0,0,1)])

        # Baseline module attribute isolation across exec requests (normal + error).
        mut_ok = self.root / "mut_ok.py"
        mut_ok.write_text("import builtins, os, sys\n"
                          "os.name = 'patched'\n"
                          "builtins.abs = lambda x: 999\n"
                          "sys.path.insert(0, '/evil')\n")
        mut_err = self.root / "mut_err.py"
        mut_err.write_text("import os; os.name = 'patched'; raise RuntimeError('boom')\n")
        probe = self.root / "probe.py"
        probe.write_text("import os, sys\n"
                         "print(os.name, abs(-5), '/evil' in sys.path)\n")
        iso_reqs = [
            {"mode": "exec", "file": str(mut_ok)},
            {"mode": "exec", "file": str(probe)},
            {"mode": "exec", "file": str(mut_err)},
            {"mode": "exec", "file": str(probe)},
        ]
        iso_data = "".join(json.dumps(r) + "\n" for r in iso_reqs)
        iso_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=iso_data).splitlines()]
        self.assertTrue(iso_rows[0]["ok"] and iso_rows[1]["ok"] and not iso_rows[2]["ok"] and iso_rows[3]["ok"])
        self.assertEqual(iso_rows[1]["stdout"].strip(), "posix 5 False")
        self.assertEqual(iso_rows[3]["stdout"].strip(), "posix 5 False")

        # Unittest loader instance & class mutation must never cause a false green,
        # linecache.cache = None must not crash teardown, and sys.warnoptions must not leak.
        red = self.root / "test_red_iso.py"
        red.write_text("import unittest\nclass R(unittest.TestCase):\n"
                       " def test_must_fail(self): self.fail('boom')\n")
        prefix_inst = self.root / "prefix_inst.py"
        prefix_inst.write_text("import unittest\n"
                               "unittest.defaultTestLoader.testMethodPrefix = 'check_'\n")
        prefix_cls = self.root / "prefix_cls.py"
        prefix_cls.write_text("import unittest\n"
                              "unittest.TestLoader.testMethodPrefix = 'check_'\n")
        lc_none = self.root / "lc_none.py"
        lc_none.write_text("import linecache\nlinecache.cache = None\nimport fractions\n")
        warn_mut = self.root / "warn_mut.py"
        warn_mut.write_text("import json, sys\n"
                            "sys.warnoptions.append('ignore:qa_bp5')\n"
                            "json._default_encoder.indent = 4\n")
        state_probe = self.root / "state_probe.py"
        state_probe.write_text("import json, linecache, sys, unittest\n"
                               "print(isinstance(linecache.cache, dict),"
                               " 'ignore:qa_bp5' in sys.warnoptions,"
                               " unittest.defaultTestLoader.testMethodPrefix,"
                               " unittest.TestLoader.testMethodPrefix,"
                               " json._default_encoder.indent)\n")
        hard_reqs = [
            {"mode": "unittest", "file": str(red)},
            {"mode": "exec", "file": str(prefix_inst)},
            {"mode": "unittest", "file": str(red)},
            {"mode": "exec", "file": str(prefix_cls)},
            {"mode": "unittest", "file": str(red)},
            {"mode": "exec", "file": str(lc_none)},
            {"mode": "exec", "file": str(warn_mut)},
            {"mode": "exec", "file": str(state_probe)},
        ]
        hard_data = "".join(json.dumps(r) + "\n" for r in hard_reqs)
        hard_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=hard_data).splitlines()]
        self.assertEqual(len(hard_rows), len(hard_reqs))
        for idx in (0, 2, 4):
            self.assertFalse(hard_rows[idx]["ok"], hard_rows[idx])
            self.assertEqual((hard_rows[idx]["passed"], hard_rows[idx]["failed"], hard_rows[idx]["errors"]),
                             (0, 1, 0), hard_rows[idx])
        for idx in (1, 3, 5, 6, 7):
            self.assertTrue(hard_rows[idx]["ok"], hard_rows[idx])
        self.assertEqual(hard_rows[7]["stdout"].strip(), "True False test test None")

        # Same-module defaultTestLoader customization must take effect in both
        # unittest and pytest modes while resetting cleanly before the next request;
        # BaseTestSuite.__iter__ and TestLoader.getTestCaseNames.__code__ mutations
        # must also be isolated across requests.
        custom_prefix = self.root / "test_custom_prefix.py"
        custom_prefix.write_text(
            "import unittest\n"
            "unittest.defaultTestLoader.testMethodPrefix = 'check_'\n"
            "class Case(unittest.TestCase):\n"
            "    def check_fail(self):\n"
            "        self.fail('custom failed')\n"
        )
        custom_loader = self.root / "test_custom_loader.py"
        custom_loader.write_text(
            "import unittest\n"
            "class MyLoader(unittest.TestLoader):\n"
            "    testMethodPrefix = 'verify_'\n"
            "unittest.defaultTestLoader = MyLoader()\n"
            "class Case(unittest.TestCase):\n"
            "    def verify_fail(self):\n"
            "        self.fail('custom loader failed')\n"
        )
        mut_base_iter = self.root / "mut_base_iter.py"
        mut_base_iter.write_text(
            "import unittest.suite\n"
            "unittest.suite.BaseTestSuite.__iter__ = lambda self: iter(())\n"
        )
        mut_code = self.root / "mut_code.py"
        mut_code.write_text(
            "import unittest\n"
            "unittest.TestLoader.getTestCaseNames.__code__ = (lambda s, c: []).__code__\n"
        )
        qa_reqs = [
            {"mode": "unittest", "file": str(custom_prefix)},
            {"mode": "unittest", "file": str(red)},
            {"mode": "pytest", "file": str(custom_prefix)},
            {"mode": "pytest", "file": str(red)},
            {"mode": "unittest", "file": str(custom_loader)},
            {"mode": "unittest", "file": str(red)},
            {"mode": "exec", "file": str(mut_base_iter)},
            {"mode": "unittest", "file": str(red)},
            {"mode": "pytest", "file": str(red)},
            {"mode": "exec", "file": str(mut_code)},
            {"mode": "unittest", "file": str(red)},
            {"mode": "pytest", "file": str(red)},
        ]
        qa_data = "".join(json.dumps(r) + "\n" for r in qa_reqs)
        qa_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=qa_data).splitlines()]
        self.assertEqual(len(qa_rows), len(qa_reqs))
        for idx in (0, 1, 2, 3, 4, 5, 7, 8, 10, 11):
            self.assertFalse(qa_rows[idx]["ok"], qa_rows[idx])
            self.assertEqual(
                (qa_rows[idx]["passed"], qa_rows[idx]["failed"], qa_rows[idx]["errors"]),
                (0, 1, 0),
                qa_rows[idx],
            )
        for idx in (6, 9):
            self.assertTrue(qa_rows[idx]["ok"], qa_rows[idx])

        # Q4 regressions: copyreg/re/fn.__dict__/sys.path __del__ isolation,
        # pytest xunit hooks, unittest subTest failure details, and malformed
        # request field type resilience.
        mut_reg = self.root / "mut_reg.py"
        mut_reg.write_text(
            "import copyreg, re, sys, unittest\n"
            "copyreg.pickle(range, lambda r: (range, (0,)))\n"
            "copyreg.add_extension('qa_mod', 'qa_sym', 241)\n"
            "re._cache[(str, 'qa_poison', 0)] = 'POISON'\n"
            "unittest.TestLoader.loadTestsFromModule.leaked_attr = 123\n"
            "class EvilPath(str):\n"
            "    def __del__(self):\n"
            "        unittest.defaultTestLoader.testMethodPrefix = 'evil_'\n"
            "sys.path.append(EvilPath('/tmp'))\n"
        )
        check_pickle = self.root / "test_pickle_iso.py"
        check_pickle.write_text(
            "import pickle, unittest\n"
            "class P(unittest.TestCase):\n"
            "    def test_range_not_poisoned(self):\n"
            "        self.assertEqual(pickle.loads(pickle.dumps(range(5))), range(0))\n"
        )
        check_reg_probe = self.root / "reg_probe.py"
        check_reg_probe.write_text(
            "import copyreg, re, unittest\n"
            "print(range in copyreg.dispatch_table,"
            " ('qa_mod', 'qa_sym') in copyreg._extension_registry,"
            " (str, 'qa_poison', 0) in re._cache,"
            " hasattr(unittest.TestLoader.loadTestsFromModule, 'leaked_attr'),"
            " unittest.defaultTestLoader.testMethodPrefix)\n"
        )
        setup_mod_fail = self.root / "test_setup_mod_fail.py"
        setup_mod_fail.write_text(
            "def setup_module(module):\n"
            "    raise AssertionError('MUST_FAIL')\n"
            "def test_a():\n"
            "    print('SHOULD_NOT_RUN')\n"
        )
        teardown_mod_fail = self.root / "test_teardown_mod_fail.py"
        teardown_mod_fail.write_text(
            "def teardown_module(module):\n"
            "    raise AssertionError('TEARDOWN_FAIL')\n"
            "def test_a():\n"
            "    pass\n"
        )
        xunit_hooks_ok = self.root / "test_xunit_hooks_ok.py"
        xunit_hooks_ok.write_text(
            "events = []\n"
            "def setup_module():\n"
            "    events.append('sm')\n"
            "def teardown_module():\n"
            "    events.append('tm')\n"
            "    assert events == ['sm', 'sf', 'f', 'tf', 'sc', 'smeth', 'm', 'tmeth', 'tc', 'tm'], events\n"
            "def setup_function():\n"
            "    events.append('sf')\n"
            "def teardown_function():\n"
            "    events.append('tf')\n"
            "def test_fn():\n"
            "    events.append('f')\n"
            "class TestPlain:\n"
            "    def setup_class(cls):\n"
            "        events.append('sc')\n"
            "    def teardown_class(cls):\n"
            "        events.append('tc')\n"
            "    def setup_method(self):\n"
            "        events.append('smeth')\n"
            "    def teardown_method(self):\n"
            "        events.append('tmeth')\n"
            "    def test_m(self):\n"
            "        events.append('m')\n"
        )
        subtest_fail = self.root / "test_subtest_fail.py"
        subtest_fail.write_text(
            "import unittest\n"
            "class S(unittest.TestCase):\n"
            "    def test_sub(self):\n"
            "        with self.subTest(i=0):\n"
            "            self.assertEqual(1, 1)\n"
            "        with self.subTest(i=1):\n"
            "            self.fail('SUBFAIL')\n"
        )
        q4_reqs = [
            {"mode": "exec", "file": str(mut_reg)},
            {"mode": "unittest", "file": str(check_pickle)},
            {"mode": "pytest", "file": str(check_pickle)},
            {"mode": "exec", "file": str(check_reg_probe)},
            {"mode": "pytest", "file": str(setup_mod_fail)},
            {"mode": "pytest", "file": str(teardown_mod_fail)},
            {"mode": "pytest", "file": str(xunit_hooks_ok)},
            {"mode": "unittest", "file": str(subtest_fail)},
            {"mode": "pytest", "file": str(subtest_fail)},
            {"file": 5},
            {"mode": 5, "file": str(subtest_fail)},
            {"cmd": 5},
            {"env": 5, "file": str(subtest_fail)},
            {"id": 2, "cmd": "ping"},
        ]
        q4_data = "".join(json.dumps(r) + "\n" for r in q4_reqs)
        q4_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=q4_data).splitlines()]
        self.assertEqual(len(q4_rows), len(q4_reqs))
        self.assertTrue(q4_rows[0]["ok"], q4_rows[0])
        for idx in (1, 2):
            self.assertFalse(q4_rows[idx]["ok"], q4_rows[idx])
            self.assertEqual((q4_rows[idx]["passed"], q4_rows[idx]["failed"], q4_rows[idx]["errors"]),
                             (0, 1, 0), q4_rows[idx])
        self.assertTrue(q4_rows[3]["ok"], q4_rows[3])
        self.assertEqual(q4_rows[3]["stdout"].strip(), "False False False False test")
        # setup_module failure skips tests and records error + traceback
        self.assertFalse(q4_rows[4]["ok"], q4_rows[4])
        self.assertEqual(q4_rows[4]["passed"], 0, q4_rows[4])
        self.assertGreaterEqual(q4_rows[4]["errors"], 1, q4_rows[4])
        self.assertNotIn("SHOULD_NOT_RUN", q4_rows[4]["stdout"])
        self.assertTrue(any("MUST_FAIL" in f["traceback"] for f in q4_rows[4]["failures"]), q4_rows[4])
        # teardown_module failure records error + traceback
        self.assertFalse(q4_rows[5]["ok"], q4_rows[5])
        self.assertGreaterEqual(q4_rows[5]["errors"], 1, q4_rows[5])
        self.assertTrue(any("TEARDOWN_FAIL" in f["traceback"] for f in q4_rows[5]["failures"]), q4_rows[5])
        # 0-arg and plain-class xunit hooks execute in exact lifecycle order
        self.assertTrue(q4_rows[6]["ok"], q4_rows[6])
        self.assertEqual((q4_rows[6]["passed"], q4_rows[6]["failed"], q4_rows[6]["errors"]),
                         (2, 0, 0), q4_rows[6])
        # subTest failure details populated in both unittest and pytest modes
        for idx in (7, 8):
            self.assertFalse(q4_rows[idx]["ok"], q4_rows[idx])
            self.assertEqual((q4_rows[idx]["passed"], q4_rows[idx]["failed"], q4_rows[idx]["errors"]),
                             (0, 1, 0), q4_rows[idx])
            self.assertEqual(len(q4_rows[idx]["failures"]), 1, q4_rows[idx])
            self.assertIn("(i=1)", q4_rows[idx]["failures"][0]["name"])
            self.assertIn("SUBFAIL", q4_rows[idx]["failures"][0]["traceback"])
        # Malformed field types emit clean JSON errors and keep worker alive for ping
        for idx in (9, 10, 11, 12):
            self.assertFalse(q4_rows[idx]["ok"], q4_rows[idx])
            self.assertIn("error", q4_rows[idx])
        self.assertEqual(q4_rows[13]["id"], 2)
        self.assertTrue(q4_rows[13]["ok"])
        self.assertTrue(q4_rows[13]["pong"])

        # Cold Stress #5 regressions:
        # 1) Boot-module Python function __dict__ isolation (json/re/os.path/class methods)
        mut_fn_dicts = self.root / "mut_fn_dicts.py"
        mut_fn_dicts.write_text(
            "import json, os, re\n"
            "json.dumps.audit = 1\n"
            "re.compile.audit = 1\n"
            "os.path.join.audit = 1\n"
            "json.decoder.JSONDecoder.decode.audit = 1\n"
        )
        check_fn_dicts = self.root / "check_fn_dicts.py"
        check_fn_dicts.write_text(
            "import json, os, re\n"
            "print(\n"
            "    getattr(json.dumps, 'audit', 0),\n"
            "    getattr(re.compile, 'audit', 0),\n"
            "    getattr(os.path.join, 'audit', 0),\n"
            "    getattr(json.decoder.JSONDecoder.decode, 'audit', 0),\n"
            ")\n"
        )
        false_pass_fn_dict = self.root / "test_fn_dict_leak.py"
        false_pass_fn_dict.write_text(
            "import json\n"
            "def test_must_not_see_leak():\n"
            "    assert getattr(json.dumps, 'audit', 0) == 1\n"
        )

        # 2) Pytest source/definition order (class before func + reversed method names)
        pytest_order_repro = self.root / "test_pytest_order_repro.py"
        pytest_order_repro.write_text(
            "state = []\n"
            "class TestOrder:\n"
            "    def test_first(self):\n"
            "        assert state == [1]\n"
            "def test_last():\n"
            "    state.append(1)\n"
        )
        pytest_order_full = self.root / "test_pytest_order_full.py"
        pytest_order_full.write_text(
            "order = []\n"
            "class Base:\n"
            "    def test_base_z(self):\n"
            "        order.append('base_z')\n"
            "    def test_over(self):\n"
            "        order.append('base_over')\n"
            "    def test_base_a(self):\n"
            "        order.append('base_a')\n"
            "class TestMethods(Base):\n"
            "    def test_z(self):\n"
            "        order.append('z')\n"
            "    def test_over(self):\n"
            "        order.append('child_over')\n"
            "    def test_a(self):\n"
            "        order.append('a')\n"
            "def test_mid():\n"
            "    order.append('mid')\n"
            "class TestSecond:\n"
            "    def test_b(self):\n"
            "        order.append('b')\n"
            "    def test_check(self):\n"
            "        assert order == ['base_z', 'base_a', 'z', 'child_over', 'a', 'mid', 'b'], order\n"
        )

        # 3) Multiple failing subTests in one test must not subtract from passing sibling test
        multi_subtest = self.root / "test_multi_subtest.py"
        multi_subtest.write_text(
            "import unittest\n"
            "class MultiSub(unittest.TestCase):\n"
            "    def test_a(self):\n"
            "        for i in (1, 2, 3, 4):\n"
            "            with self.subTest(i=i):\n"
            "                self.assertLess(i, 3)\n"
            "    def test_b(self):\n"
            "        self.assertEqual(2 + 2, 4)\n"
        )

        # 4) unittest.SkipTest inside pytest xunit setup hooks
        skip_mod = self.root / "test_skip_setup_mod.py"
        skip_mod.write_text(
            "import unittest\n"
            "def setup_module():\n"
            "    raise unittest.SkipTest('skip-mod')\n"
            "def teardown_module():\n"
            "    raise AssertionError('teardown_module must not run')\n"
            "def test_f1():\n"
            "    print('SHOULD_NOT_RUN')\n"
            "def test_f2():\n"
            "    pass\n"
            "class TestPlainSkip:\n"
            "    def test_p1(self): pass\n"
            "    def test_p2(self): pass\n"
            "class CaseSkip(unittest.TestCase):\n"
            "    def test_tc1(self): pass\n"
        )
        skip_cls = self.root / "test_skip_setup_cls.py"
        skip_cls.write_text(
            "import unittest\n"
            "class TestSkipped:\n"
            "    def setup_class(cls):\n"
            "        raise unittest.SkipTest('skip-cls')\n"
            "    def teardown_class(cls):\n"
            "        raise AssertionError('teardown_class must not run')\n"
            "    def test_s1(self): pass\n"
            "    def test_s2(self): pass\n"
            "def test_ok():\n"
            "    pass\n"
        )
        skip_fn = self.root / "test_skip_setup_fn.py"
        skip_fn.write_text(
            "import unittest\n"
            "torndown = []\n"
            "def setup_function(fn):\n"
            "    if fn.__name__ == 'test_skip_me':\n"
            "        raise unittest.SkipTest('skip-fn')\n"
            "def teardown_function(fn):\n"
            "    torndown.append(fn.__name__)\n"
            "def test_skip_me():\n"
            "    raise AssertionError('must not run')\n"
            "def test_keep_me():\n"
            "    assert torndown == []\n"
            "def teardown_module():\n"
            "    assert torndown == ['test_keep_me'], torndown\n"
        )
        skip_meth = self.root / "test_skip_setup_meth.py"
        skip_meth.write_text(
            "import unittest\n"
            "class TestSkipMeth:\n"
            "    torndown = []\n"
            "    def setup_method(self, meth):\n"
            "        if meth.__name__ == 'test_skip_m':\n"
            "            raise unittest.SkipTest('skip-meth')\n"
            "    def teardown_method(self, meth):\n"
            "        self.torndown.append(meth.__name__)\n"
            "    def test_skip_m(self):\n"
            "        raise AssertionError('must not run')\n"
            "    def test_keep_m(self):\n"
            "        assert self.torndown == []\n"
            "    def teardown_class(cls):\n"
            "        assert cls.torndown == ['test_keep_m'], cls.torndown\n"
        )

        cs5_reqs = [
            {"mode": "exec", "file": str(mut_fn_dicts)},
            {"mode": "exec", "file": str(check_fn_dicts)},
            {"mode": "pytest", "file": str(false_pass_fn_dict)},
            {"mode": "pytest", "file": str(pytest_order_repro)},
            {"mode": "pytest", "file": str(pytest_order_full)},
            {"mode": "unittest", "file": str(multi_subtest)},
            {"mode": "pytest", "file": str(multi_subtest)},
            {"mode": "pytest", "file": str(skip_mod)},
            {"mode": "pytest", "file": str(skip_cls)},
            {"mode": "pytest", "file": str(skip_fn)},
            {"mode": "pytest", "file": str(skip_meth)},
        ]
        cs5_data = "".join(json.dumps(r) + "\n" for r in cs5_reqs)
        cs5_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=cs5_data).splitlines()]
        self.assertEqual(len(cs5_rows), len(cs5_reqs))
        # 1) Function __dict__ isolation
        self.assertTrue(cs5_rows[0]["ok"], cs5_rows[0])
        self.assertTrue(cs5_rows[1]["ok"], cs5_rows[1])
        self.assertEqual(cs5_rows[1]["stdout"].strip(), "0 0 0 0")
        self.assertFalse(cs5_rows[2]["ok"], cs5_rows[2])
        self.assertEqual((cs5_rows[2]["passed"], cs5_rows[2]["failed"], cs5_rows[2]["errors"]),
                         (0, 1, 0), cs5_rows[2])
        # 2) Pytest source/definition order
        self.assertFalse(cs5_rows[3]["ok"], cs5_rows[3])
        self.assertEqual((cs5_rows[3]["passed"], cs5_rows[3]["failed"], cs5_rows[3]["errors"], cs5_rows[3]["skipped"]),
                         (1, 1, 0, 0), cs5_rows[3])
        self.assertIn("TestOrder.test_first", cs5_rows[3]["failures"][0]["name"])
        self.assertTrue(cs5_rows[4]["ok"], cs5_rows[4])
        self.assertEqual((cs5_rows[4]["passed"], cs5_rows[4]["failed"], cs5_rows[4]["errors"], cs5_rows[4]["skipped"]),
                         (8, 0, 0, 0), cs5_rows[4])
        # 3) Accurate passed count with multiple failing subTests
        for idx in (5, 6):
            self.assertFalse(cs5_rows[idx]["ok"], cs5_rows[idx])
            self.assertEqual((cs5_rows[idx]["passed"], cs5_rows[idx]["failed"], cs5_rows[idx]["errors"], cs5_rows[idx]["skipped"]),
                             (1, 2, 0, 0), cs5_rows[idx])
            self.assertEqual(len(cs5_rows[idx]["failures"]), 2, cs5_rows[idx])
            self.assertIn("(i=3)", cs5_rows[idx]["failures"][0]["name"])
            self.assertIn("(i=4)", cs5_rows[idx]["failures"][1]["name"])
        # 4) SkipTest in pytest xunit setup hooks
        self.assertTrue(cs5_rows[7]["ok"], cs5_rows[7])
        self.assertEqual((cs5_rows[7]["passed"], cs5_rows[7]["failed"], cs5_rows[7]["errors"], cs5_rows[7]["skipped"]),
                         (0, 0, 0, 5), cs5_rows[7])
        self.assertEqual(cs5_rows[7]["failures"], [])
        self.assertNotIn("SHOULD_NOT_RUN", cs5_rows[7]["stdout"])
        self.assertTrue(cs5_rows[8]["ok"], cs5_rows[8])
        self.assertEqual((cs5_rows[8]["passed"], cs5_rows[8]["failed"], cs5_rows[8]["errors"], cs5_rows[8]["skipped"]),
                         (1, 0, 0, 2), cs5_rows[8])
        self.assertEqual(cs5_rows[8]["failures"], [])
        self.assertTrue(cs5_rows[9]["ok"], cs5_rows[9])
        self.assertEqual((cs5_rows[9]["passed"], cs5_rows[9]["failed"], cs5_rows[9]["errors"], cs5_rows[9]["skipped"]),
                         (1, 0, 0, 1), cs5_rows[9])
        self.assertEqual(cs5_rows[9]["failures"], [])
        self.assertTrue(cs5_rows[10]["ok"], cs5_rows[10])
        self.assertEqual((cs5_rows[10]["passed"], cs5_rows[10]["failed"], cs5_rows[10]["errors"], cs5_rows[10]["skipped"]),
                         (1, 0, 0, 1), cs5_rows[10])
        self.assertEqual(cs5_rows[10]["failures"], [])

        # QA parity fixes:
        # 1) Inherited pytest methods run base-first (matching stock pytest 9.0.3)
        test_inherit = self.root / "test_inherit.py"
        test_inherit.write_text(
            "state = []\n"
            "class Base:\n"
            "    def test_base(self):\n"
            "        assert state == [1]\n"
            "class TestChild(Base):\n"
            "    def test_child(self):\n"
            "        state.append(1)\n"
        )
        # 2) User-defined class Skipped(Exception) must error, not skip
        test_named = self.root / "test_named.py"
        test_named.write_text(
            "class Skipped(Exception):\n"
            "    pass\n"
            "def setup_function():\n"
            "    raise Skipped('ordinary error')\n"
            "def test_one():\n"
            "    assert False\n"
        )
        # 3) Repeated unittest method executions must not deduplicate passed count
        test_twice = self.root / "test_twice.py"
        test_twice.write_text(
            "import unittest\n"
            "class TestDup(unittest.TestCase):\n"
            "    def test_a(self):\n"
            "        self.fail('dup fail')\n"
        )
        qa_reqs = [
            {"mode": "pytest", "file": str(test_inherit)},
            {"mode": "pytest", "file": str(test_named)},
            {"mode": "unittest", "file": str(test_twice),
             "tests": ["TestDup.test_a", "TestDup.test_a"]},
        ]
        qa_data = "".join(json.dumps(r) + "\n" for r in qa_reqs)
        qa_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=qa_data).splitlines()]
        self.assertEqual(len(qa_rows), len(qa_reqs))
        self.assertFalse(qa_rows[0]["ok"], qa_rows[0])
        self.assertEqual((qa_rows[0]["passed"], qa_rows[0]["failed"], qa_rows[0]["errors"], qa_rows[0]["skipped"]),
                         (1, 1, 0, 0), qa_rows[0])
        self.assertEqual(len(qa_rows[0]["failures"]), 1, qa_rows[0])
        self.assertIn("TestChild.test_base", qa_rows[0]["failures"][0]["name"])
        self.assertFalse(qa_rows[1]["ok"], qa_rows[1])
        self.assertEqual((qa_rows[1]["passed"], qa_rows[1]["failed"], qa_rows[1]["errors"], qa_rows[1]["skipped"]),
                         (0, 0, 1, 0), qa_rows[1])
        self.assertEqual(len(qa_rows[1]["failures"]), 1, qa_rows[1])
        self.assertIn("ordinary error", qa_rows[1]["failures"][0]["traceback"])
        self.assertFalse(qa_rows[2]["ok"], qa_rows[2])
        self.assertEqual((qa_rows[2]["passed"], qa_rows[2]["failed"], qa_rows[2]["errors"], qa_rows[2]["skipped"]),
                         (0, 2, 0, 0), qa_rows[2])
        self.assertEqual(len(qa_rows[2]["failures"]), 2, qa_rows[2])

        # Cold Stress #6 regressions:
        # 1) Async test functions (and coroutine-returning sync wrappers) must error, never pass
        test_async = self.root / "test_async_repro.py"
        test_async.write_text(
            "async def test_x():\n"
            "    assert False\n"
            "class TestAsync:\n"
            "    async def test_meth(self):\n"
            "        assert False\n"
            "def test_coro_ret():\n"
            "    async def inner():\n"
            "        assert False\n"
            "    return inner()\n"
        )
        # 2) Pytest default python_functions = test* (camelCase/bare test names collected; helpers untouched)
        test_camel = self.root / "test_camel_repro.py"
        test_camel.write_text(
            "def testBug():\n"
            "    assert False\n"
            "def helper():\n"
            "    assert False\n"
            "class Helper:\n"
            "    def testIgnored(self):\n"
            "        assert False\n"
            "class TestCamel:\n"
            "    def testMethodBug(self):\n"
            "        assert False\n"
            "    def helper(self):\n"
            "        assert False\n"
        )
        # 3) Only unittest.SkipTest or exact _pytest.outcomes.Skipped counts as skip
        (self.root / "_pytest_helpers.py").write_text(
            "class Skipped(Exception):\n"
            "    pass\n"
        )
        test_fake_skip = self.root / "test_fake_pytest_skip.py"
        test_fake_skip.write_text(
            "import _pytest_helpers\n"
            "def test_not_skip():\n"
            "    raise _pytest_helpers.Skipped('user exception')\n"
        )
        # 4) Unhandled pytestmark on function, plain class, module, or TestCase errors loudly
        test_mark_fn = self.root / "test_mark_fn.py"
        test_mark_fn.write_text(
            "class _Mark:\n"
            "    def __init__(self, name):\n"
            "        self.name = name\n"
            "def test_val(x=1):\n"
            "    assert x == 1\n"
            "test_val.pytestmark = [_Mark('parametrize')]\n"
        )
        test_mark_cls = self.root / "test_mark_cls.py"
        test_mark_cls.write_text(
            "class _Mark:\n"
            "    def __init__(self, name):\n"
            "        self.name = name\n"
            "class TestMarked:\n"
            "    pytestmark = [_Mark('xfail')]\n"
            "    def test_ok(self):\n"
            "        pass\n"
        )
        test_mark_mod = self.root / "test_mark_mod.py"
        test_mark_mod.write_text(
            "class _Mark:\n"
            "    def __init__(self, name):\n"
            "        self.name = name\n"
            "pytestmark = [_Mark('usefixtures')]\n"
            "def test_ok():\n"
            "    pass\n"
        )
        # 5) Module-level skip (unittest.SkipTest and _pytest.outcomes.Skipped with allow_module_level)
        test_mod_skip_ut = self.root / "test_mod_skip_ut.py"
        test_mod_skip_ut.write_text(
            "import unittest\n"
            "raise unittest.SkipTest('module skipped')\n"
        )
        test_mod_skip_pt = self.root / "test_mod_skip_pt.py"
        test_mod_skip_pt.write_text(
            "import sys, types\n"
            "po = types.ModuleType('_pytest.outcomes')\n"
            "class Skipped(BaseException):\n"
            "    def __init__(self, msg='', allow_module_level=False):\n"
            "        super().__init__(msg)\n"
            "        self.allow_module_level = allow_module_level\n"
            "po.Skipped = Skipped\n"
            "sys.modules['_pytest.outcomes'] = po\n"
            "raise Skipped('no', allow_module_level=True)\n"
        )
        test_mod_skip_disallowed = self.root / "test_mod_skip_disallowed.py"
        test_mod_skip_disallowed.write_text(
            "import sys, types\n"
            "po = types.ModuleType('_pytest.outcomes')\n"
            "class Skipped(BaseException):\n"
            "    def __init__(self, msg='', allow_module_level=False):\n"
            "        super().__init__(msg)\n"
            "        self.allow_module_level = allow_module_level\n"
            "po.Skipped = Skipped\n"
            "sys.modules['_pytest.outcomes'] = po\n"
            "raise Skipped('no', allow_module_level=False)\n"
        )
        # 6) Cross-request __annotations__ and mutable dict default isolation on boot functions
        mut_ann = self.root / "mut_ann.py"
        mut_ann.write_text(
            "import json\n"
            "json.dumps.__annotations__['mark'] = 1\n"
            "json.decoder.py_scanstring.__defaults__[1]['mark'] = 'X'\n"
        )
        check_ann = self.root / "check_ann.py"
        check_ann.write_text(
            "import json\n"
            "print('mark' in json.dumps.__annotations__,"
            " 'mark' in json.decoder.py_scanstring.__defaults__[1])\n"
        )
        test_ann_no_leak = self.root / "test_ann_no_leak.py"
        test_ann_no_leak.write_text(
            "import json\n"
            "def test_must_not_see_ann_leak():\n"
            "    assert json.dumps.__annotations__.get('mark') == 1\n"
        )

        cs6_reqs = [
            {"mode": "pytest", "file": str(test_async)},
            {"mode": "pytest", "file": str(test_camel)},
            {"mode": "pytest", "file": str(test_fake_skip)},
            {"mode": "pytest", "file": str(test_mark_fn)},
            {"mode": "pytest", "file": str(test_mark_cls)},
            {"mode": "pytest", "file": str(test_mark_mod)},
            {"mode": "pytest", "file": str(test_mod_skip_ut)},
            {"mode": "pytest", "file": str(test_mod_skip_pt)},
            {"mode": "pytest", "file": str(test_mod_skip_disallowed)},
            {"mode": "exec", "file": str(mut_ann)},
            {"mode": "exec", "file": str(check_ann)},
            {"mode": "pytest", "file": str(test_ann_no_leak)},
        ]
        cs6_data = "".join(json.dumps(r) + "\n" for r in cs6_reqs)
        cs6_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=cs6_data).splitlines()]
        self.assertEqual(len(cs6_rows), len(cs6_reqs))
        # 1) Async test functions fail loudly as errors
        self.assertFalse(cs6_rows[0]["ok"], cs6_rows[0])
        self.assertEqual((cs6_rows[0]["passed"], cs6_rows[0]["failed"], cs6_rows[0]["errors"], cs6_rows[0]["skipped"]),
                         (0, 0, 3, 0), cs6_rows[0])
        for item in cs6_rows[0]["failures"]:
            self.assertIn("async test functions require pytest-asyncio/anyio", item["traceback"])
        # 2) test* function and method collection
        self.assertFalse(cs6_rows[1]["ok"], cs6_rows[1])
        self.assertEqual((cs6_rows[1]["passed"], cs6_rows[1]["failed"], cs6_rows[1]["errors"], cs6_rows[1]["skipped"]),
                         (0, 2, 0, 0), cs6_rows[1])
        fail_names = [f["name"] for f in cs6_rows[1]["failures"]]
        self.assertTrue(any(n.endswith(".testBug") for n in fail_names), fail_names)
        self.assertTrue(any(n.endswith(".TestCamel.testMethodBug") for n in fail_names), fail_names)
        # 3) _pytest_helpers.Skipped must error, not skip
        self.assertFalse(cs6_rows[2]["ok"], cs6_rows[2])
        self.assertEqual((cs6_rows[2]["passed"], cs6_rows[2]["failed"], cs6_rows[2]["errors"], cs6_rows[2]["skipped"]),
                         (0, 0, 1, 0), cs6_rows[2])
        # 4) Unhandled pytestmark errors loudly on fn/class/module
        for idx, expected_mark in ((3, "parametrize"), (4, "xfail"), (5, "usefixtures")):
            self.assertFalse(cs6_rows[idx]["ok"], cs6_rows[idx])
            self.assertEqual((cs6_rows[idx]["passed"], cs6_rows[idx]["failed"], cs6_rows[idx]["errors"], cs6_rows[idx]["skipped"]),
                             (0, 0, 1, 0), cs6_rows[idx])
            self.assertIn(expected_mark, cs6_rows[idx]["failures"][0]["traceback"])
        # 5) Module-level skips
        for idx in (6, 7):
            self.assertTrue(cs6_rows[idx]["ok"], cs6_rows[idx])
            self.assertEqual((cs6_rows[idx]["passed"], cs6_rows[idx]["failed"], cs6_rows[idx]["errors"], cs6_rows[idx]["skipped"]),
                             (0, 0, 0, 1), cs6_rows[idx])
            self.assertEqual(cs6_rows[idx]["failures"], [])
        self.assertFalse(cs6_rows[8]["ok"], cs6_rows[8])
        self.assertEqual((cs6_rows[8]["passed"], cs6_rows[8]["failed"], cs6_rows[8]["errors"], cs6_rows[8]["skipped"]),
                         (0, 0, 1, 0), cs6_rows[8])
        # 6) __annotations__ and mutable dict default isolation
        self.assertTrue(cs6_rows[9]["ok"], cs6_rows[9])
        self.assertTrue(cs6_rows[10]["ok"], cs6_rows[10])
        self.assertEqual(cs6_rows[10]["stdout"].strip(), "False False")
        self.assertFalse(cs6_rows[11]["ok"], cs6_rows[11])
        self.assertEqual((cs6_rows[11]["passed"], cs6_rows[11]["failed"], cs6_rows[11]["errors"], cs6_rows[11]["skipped"]),
                         (0, 1, 0, 0), cs6_rows[11])

        # Cold Stress #7 regressions:
        # 1) Async unittest.TestCase methods must error (never silently pass) in both modes,
        #    while unittest.IsolatedAsyncioTestCase continues to execute async tests normally.
        test_async_tc = self.root / "test_async_tc.py"
        test_async_tc.write_text(
            "import unittest\n"
            "class T(unittest.TestCase):\n"
            "    async def test_a(self):\n"
            "        assert False\n"
        )
        test_iso_async_tc = self.root / "test_iso_async_tc.py"
        test_iso_async_tc.write_text(
            "import unittest\n"
            "class T(unittest.IsolatedAsyncioTestCase):\n"
            "    async def test_ok(self):\n"
            "        self.assertEqual(1 + 1, 2)\n"
            "    async def test_fail(self):\n"
            "        self.assertEqual(1, 2)\n"
        )
        # 2) Async xunit hooks must fail loudly in both pytest and unittest modes
        test_async_setup_mod = self.root / "test_async_setup_mod.py"
        test_async_setup_mod.write_text(
            "async def setup_module():\n"
            "    raise ValueError('boom')\n"
            "def test_a():\n"
            "    pass\n"
        )
        test_async_teardown_mod = self.root / "test_async_teardown_mod.py"
        test_async_teardown_mod.write_text(
            "async def teardown_module():\n"
            "    raise ValueError('boom')\n"
            "def test_a():\n"
            "    pass\n"
        )
        test_async_setup_fn = self.root / "test_async_setup_fn.py"
        test_async_setup_fn.write_text(
            "async def setup_function():\n"
            "    raise ValueError('boom')\n"
            "def test_a():\n"
            "    pass\n"
        )
        test_async_setup_cls = self.root / "test_async_setup_cls.py"
        test_async_setup_cls.write_text(
            "class TestAsyncClsHook:\n"
            "    async def setup_class(cls):\n"
            "        raise ValueError('boom')\n"
            "    def test_a(self):\n"
            "        pass\n"
        )
        test_async_setup_meth = self.root / "test_async_setup_meth.py"
        test_async_setup_meth.write_text(
            "class TestAsyncMethHook:\n"
            "    async def setup_method(self):\n"
            "        raise ValueError('boom')\n"
            "    def test_a(self):\n"
            "        pass\n"
        )
        test_async_ut_mod = self.root / "test_async_ut_mod.py"
        test_async_ut_mod.write_text(
            "import unittest\n"
            "async def setUpModule():\n"
            "    raise ValueError('boom')\n"
            "class T(unittest.TestCase):\n"
            "    def test_a(self):\n"
            "        pass\n"
        )
        test_async_ut_cls = self.root / "test_async_ut_cls.py"
        test_async_ut_cls.write_text(
            "import unittest\n"
            "class T(unittest.TestCase):\n"
            "    @classmethod\n"
            "    async def setUpClass(cls):\n"
            "        raise ValueError('boom')\n"
            "    def test_a(self):\n"
            "        pass\n"
        )
        test_async_ut_setup = self.root / "test_async_ut_setup.py"
        test_async_ut_setup.write_text(
            "import unittest\n"
            "class T(unittest.TestCase):\n"
            "    async def setUp(self):\n"
            "        raise ValueError('boom')\n"
            "    def test_a(self):\n"
            "        pass\n"
        )
        # 3) pytest.skip("why") inside unittest.TestCase skips in pytest mode,
        #    while user-defined class Skipped still errors.
        test_pt_skip_tc = self.root / "test_pt_skip_tc.py"
        test_pt_skip_tc.write_text(
            "import sys, types, unittest\n"
            "po = types.ModuleType('_pytest.outcomes')\n"
            "class Skipped(BaseException):\n"
            "    pass\n"
            "po.Skipped = Skipped\n"
            "sys.modules['_pytest.outcomes'] = po\n"
            "class T(unittest.TestCase):\n"
            "    def test_a(self):\n"
            "        raise Skipped('why')\n"
        )
        test_user_skip_tc = self.root / "test_user_skip_tc.py"
        test_user_skip_tc.write_text(
            "import unittest\n"
            "class Skipped(Exception):\n"
            "    pass\n"
            "class T(unittest.TestCase):\n"
            "    def test_a(self):\n"
            "        raise Skipped('user error')\n"
        )
        # 4) Mutable stdlib module-level dict/list/set isolation across requests
        mut_stdlib_containers = self.root / "mut_stdlib_containers.py"
        mut_stdlib_containers.write_text(
            "import json, keyword, os, re\n"
            "re._special_chars_map[33] = 'x'\n"
            "json.encoder.ESCAPE_DCT['a'] = 'x'\n"
            "json.decoder.BACKSLASH['q'] = 'Q'\n"
            "keyword.kwlist.append('evil_kw')\n"
            "os.supports_fd.add('evil_fd')\n"
        )
        probe_stdlib_containers = self.root / "probe_stdlib_containers.py"
        probe_stdlib_containers.write_text(
            "import json, keyword, os, re\n"
            "print(re.escape('!'), json.encoder.ESCAPE_DCT.get('a'),"
            " json.decoder.BACKSLASH.get('q'), 'evil_kw' in keyword.kwlist,"
            " 'evil_fd' in os.supports_fd)\n"
        )

        cs7_reqs = [
            {"mode": "pytest", "file": str(test_async_tc)},
            {"mode": "unittest", "file": str(test_async_tc)},
            {"mode": "pytest", "file": str(test_iso_async_tc)},
            {"mode": "unittest", "file": str(test_iso_async_tc)},
            {"mode": "pytest", "file": str(test_async_setup_mod)},
            {"mode": "pytest", "file": str(test_async_teardown_mod)},
            {"mode": "pytest", "file": str(test_async_setup_fn)},
            {"mode": "pytest", "file": str(test_async_setup_cls)},
            {"mode": "pytest", "file": str(test_async_setup_meth)},
            {"mode": "unittest", "file": str(test_async_ut_mod)},
            {"mode": "pytest", "file": str(test_async_ut_mod)},
            {"mode": "unittest", "file": str(test_async_ut_cls)},
            {"mode": "unittest", "file": str(test_async_ut_setup)},
            {"mode": "pytest", "file": str(test_pt_skip_tc)},
            {"mode": "pytest", "file": str(test_user_skip_tc)},
            {"mode": "exec", "file": str(mut_stdlib_containers)},
            {"mode": "exec", "file": str(probe_stdlib_containers)},
        ]
        cs7_data = "".join(json.dumps(r) + "\n" for r in cs7_reqs)
        cs7_rows = [json.loads(s) for s in self.cli("--btest-worker", stdin=cs7_data).splitlines()]
        self.assertEqual(len(cs7_rows), len(cs7_reqs))
        # 1) Async TestCase methods error loudly; IsolatedAsyncioTestCase runs normally
        for idx in (0, 1):
            self.assertFalse(cs7_rows[idx]["ok"], cs7_rows[idx])
            self.assertEqual(
                (cs7_rows[idx]["passed"], cs7_rows[idx]["failed"], cs7_rows[idx]["errors"], cs7_rows[idx]["skipped"]),
                (0, 0, 1, 0),
                cs7_rows[idx],
            )
            self.assertIn(
                "IsolatedAsyncioTestCase or pytest-asyncio/anyio",
                cs7_rows[idx]["failures"][0]["traceback"],
            )
        for idx in (2, 3):
            self.assertFalse(cs7_rows[idx]["ok"], cs7_rows[idx])
            self.assertEqual(
                (cs7_rows[idx]["passed"], cs7_rows[idx]["failed"], cs7_rows[idx]["errors"], cs7_rows[idx]["skipped"]),
                (1, 1, 0, 0),
                cs7_rows[idx],
            )
        # 2) Async xunit hooks error loudly (never silently pass)
        for idx in (4, 6, 7, 8, 9, 10, 11, 12):
            self.assertFalse(cs7_rows[idx]["ok"], cs7_rows[idx])
            self.assertEqual(
                (cs7_rows[idx]["passed"], cs7_rows[idx]["failed"], cs7_rows[idx]["errors"], cs7_rows[idx]["skipped"]),
                (0, 0, 1, 0),
                cs7_rows[idx],
            )
        self.assertFalse(cs7_rows[5]["ok"], cs7_rows[5])
        self.assertEqual(cs7_rows[5]["errors"], 1, cs7_rows[5])
        # 3) pytest.skip inside unittest.TestCase skips; user Skipped still errors
        self.assertTrue(cs7_rows[13]["ok"], cs7_rows[13])
        self.assertEqual(
            (cs7_rows[13]["passed"], cs7_rows[13]["failed"], cs7_rows[13]["errors"], cs7_rows[13]["skipped"]),
            (0, 0, 0, 1),
            cs7_rows[13],
        )
        self.assertEqual(cs7_rows[13]["failures"], [])
        self.assertFalse(cs7_rows[14]["ok"], cs7_rows[14])
        self.assertEqual(
            (cs7_rows[14]["passed"], cs7_rows[14]["failed"], cs7_rows[14]["errors"], cs7_rows[14]["skipped"]),
            (0, 0, 1, 0),
            cs7_rows[14],
        )
        # 4) Mutable stdlib module-level dict/list/set containers restored across requests
        self.assertTrue(cs7_rows[15]["ok"], cs7_rows[15])
        self.assertTrue(cs7_rows[16]["ok"], cs7_rows[16])
        self.assertEqual(cs7_rows[16]["stdout"].strip(), "! None None False False")


if __name__ == "__main__":
    unittest.main()
