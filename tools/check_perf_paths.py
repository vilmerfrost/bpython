"""Run with ./bpython tools/check_perf_paths.py against a built interpreter."""

import errno
import io
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import threading
import unittest


SIZES = (0, 1, 7, 8, 15, 16, 65535, 65536, 65537)


class PerfPaths(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_subprocess(self):
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        self.addCleanup(os.close, w)
        os.set_inheritable(w, True)
        child = """import os, sys
for fd, expected in zip(map(int, sys.argv[1:3]), sys.argv[3]):
    try:
        os.fstat(fd)
        actual = '1'
    except OSError:
        actual = '0'
    assert actual == expected, (fd, expected)
print(os.environ['PROBE'], os.getcwd())
"""
        for opts, expected in [({}, '00'), ({'pass_fds': (r,)}, '10'),
                               ({'close_fds': False}, '01'),
                               ({'start_new_session': True}, '00'),
                               ({'preexec_fn': lambda: None}, '00')]:
            p = subprocess.run([sys.executable, '-c', child, str(r), str(w), expected],
                               env=dict(os.environ, PROBE='OK'), cwd=self.root,
                               capture_output=True, text=True, **opts)
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertEqual(p.stdout.strip(), 'OK ' + os.path.realpath(self.root))
            self.assertFalse(os.get_inheritable(r))
            self.assertTrue(os.get_inheritable(w))
        os.write(w, b'x')
        self.assertEqual(os.read(r, 1), b'x')
        session = subprocess.check_output(
            [sys.executable, '-c', 'import os; print(os.getsid(0) == os.getpid())'],
            start_new_session=True)
        self.assertEqual(session.strip(), b'True')
        before = os.getcwd()
        self.assertEqual(subprocess.check_output(
            ['/bin/pwd'], preexec_fn=lambda: os.chdir('/')).strip(), b'/')
        self.assertEqual(os.getcwd(), before)
        target = self.root / 'noexec'
        with self.assertRaises(FileNotFoundError):
            subprocess.run([str(target)])
        target.write_text('exit 0\n')
        with self.assertRaises(PermissionError):
            subprocess.run([str(target)])
        with self.assertRaises(OSError) as exc:
            subprocess.run(['/bin/echo', 'x' * 2097152], stdout=subprocess.DEVNULL)
        self.assertEqual(exc.exception.errno, errno.E2BIG)
        for sig in ('PIPE', 'INT'):
            p = subprocess.run(['/bin/sh', '-c', 'kill -' + sig + ' $$; exit 42'])
            self.assertEqual(p.returncode, -getattr(signal, 'SIG' + sig))

    def test_stdio_cloexec(self):
        # Use a private stdin, so the test leaves the runner's stdio intact.
        child = """import os, subprocess
os.set_inheritable(0, False)
for keep in [(), (0,)]:
    status = subprocess.run(['/bin/test' if os.path.exists('/bin/test') else '/usr/bin/test',
                             '-p', '/dev/fd/0'], pass_fds=keep).returncode
    assert status == (0 if keep else 1), (keep, status)
    assert not os.get_inheritable(0)
"""
        subprocess.run([sys.executable, '-c', child], input=b'', check=True)

    def test_cache(self):
        cache = self.root / 'cache'
        env = dict(os.environ, XDG_CACHE_HOME=str(cache), BPYTHON_NO_BYTECODE_CACHE='0')
        path = self.root / 'sample.py'
        src = '"""doc"""\nprint("MARKER11", __debug__, __doc__, __file__)\n#' + 'x' * 1200
        path.write_text(src)

        def run(*flags, file=path, **extra):
            return subprocess.check_output([sys.executable, *flags, str(file)],
                                           env=dict(env, **extra)).strip()

        expected = b'MARKER11 True doc ' + os.fsencode(path)
        self.assertEqual(run(), expected)
        files = [f for f in cache.rglob('*.bpyc') if b'MARKER11' in f.read_bytes()]
        self.assertEqual(len(files), 1)
        entry = files[0]
        body = entry.read_bytes()
        for damaged in (body[:12], body[:-1], body.replace(b'MARKER11', b'MARKER22')):
            entry.write_bytes(damaged)
            self.assertEqual(run(), expected)
            self.assertEqual(entry.read_bytes(), body)
        self.assertEqual(run('-O'), expected.replace(b'True', b'False'))
        self.assertEqual(run('-OO'), expected.replace(b'True doc', b'False None'))
        other = self.root / 'other.py'
        other.write_text(src)
        self.assertEqual(run(file=other), expected.replace(b'sample.py', b'other.py'))
        path.write_text(src.replace('MARKER11', 'MARKER22'))
        self.assertEqual(run(), expected.replace(b'MARKER11', b'MARKER22'))
        path.write_text(src)
        off = self.root / 'off'
        self.assertEqual(run(XDG_CACHE_HOME=str(off), BPYTHON_NO_BYTECODE_CACHE='1'), expected)
        self.assertFalse(off.exists())
        self.assertEqual(run(XDG_CACHE_HOME=str(path)), expected)
        locked = self.root / 'readonly'
        locked.mkdir(mode=0o555)
        try:
            self.assertEqual(run(XDG_CACHE_HOME=str(locked)), expected)
            if os.geteuid() != 0:
                self.assertEqual(list(locked.iterdir()), [])
        finally:
            locked.chmod(0o700)
        entry.unlink()
        procs = [subprocess.Popen([sys.executable, str(path)], env=env,
                                  stdout=subprocess.PIPE) for _ in range(4)]
        results = [(p.communicate()[0].strip(), p.returncode) for p in procs]
        self.assertEqual(results, [(expected, 0)] * 4)
        self.assertEqual(run(), expected)
        self.assertFalse(list(cache.rglob('*.tmp.*')))
        path.write_text("print(1 is 1)\n#" + 'x' * 1200)
        for _ in range(2):
            p = subprocess.run([sys.executable, '-Walways', str(path)], env=env,
                               capture_output=True, check=True)
            self.assertIn(b'SyntaxWarning', p.stderr)

    def test_file_text(self):
        path = self.root / 'stream'
        for n in SIZES:
            prefix = 'a' * n
            path.write_bytes(prefix.encode())
            with io.FileIO(path) as raw:
                self.assertEqual(raw.readall(), prefix.encode())
            for tail in ('\r\nend', 'é\rX\n', '漢\r\n😀\n\r', '😀'):
                text = prefix + tail
                path.write_bytes(text.encode())
                with open(path, encoding='utf-8') as f:
                    actual = f.read(1) + f.read()
                    self.assertEqual(actual, text.replace('\r\n', '\n').replace('\r', '\n'))
        for data in (b'\xff', b'\xe2\x82', b'\xf0\x9fX'):
            path.write_bytes(b'a' * 65535 + data)
            with open(path, encoding='utf-8') as f:
                with self.assertRaises(UnicodeDecodeError):
                    f.read()
            for policy in ('replace', 'ignore'):
                with open(path, encoding='utf-8', errors=policy) as f:
                    self.assertEqual(f.read(65536) + f.read(),
                                     'a' * 65535 + data.decode('utf-8', policy))

    def test_seek_across_boundary(self):
        prefix = 'a' * 65535
        for tail in ('\rXY', '\r\nXY', '\réXY', 'éXY', '漢XY', '😀XY', '\r😀XY'):
            for newline in (None, ''):
                data = (prefix + tail).encode()
                for count in (65535, 65536):
                    with io.TextIOWrapper(io.BytesIO(data), encoding='utf-8',
                                          newline=newline) as f:
                        f._CHUNK_SIZE = 65536
                        head = f.read(count)
                        pos = f.tell()
                        rest = f.read()
                        expected = prefix + tail
                        if newline is None:
                            expected = expected.replace('\r\n', '\n').replace('\r', '\n')
                        self.assertEqual(head + rest, expected)
                        f.seek(pos)
                        self.assertEqual(f.read(), rest)
        for encoding in ('utf-16-le', 'utf-16-be', 'utf-32-le', 'utf-32-be'):
            data = ('a' * 7 + '\r😀Y').encode(encoding)
            with io.TextIOWrapper(io.BytesIO(data), encoding=encoding) as f:
                f._CHUNK_SIZE = len(('a' * 7 + '\r').encode(encoding))
                self.assertEqual(f.read(8), 'a' * 7 + '\n')
                pos = f.tell()
                self.assertEqual(f.read(), '😀Y')
                f.seek(pos)
                self.assertEqual(f.read(), '😀Y')

    def test_nonblocking(self):
        r, w = os.pipe()
        with io.FileIO(r) as reader, io.FileIO(w, 'w') as writer:
            os.set_blocking(r, False)
            os.set_blocking(w, False)
            self.assertIsNone(reader.readall())
            self.assertIsNone(reader.read(1))
            self.assertIsNone(reader.readinto(bytearray(8)))
            self.assertEqual(writer.write(b'abc'), 3)
            self.assertEqual(reader.readall(), b'abc')
            for _ in range(1024):
                if writer.write(b'x' * 4096) is None:
                    break
            else:
                self.fail('pipe did not fill')

    def test_json(self):
        class D(dict):
            pass

        class L(list):
            def __iter__(self):
                return iter([99])

        class T(tuple):
            def __iter__(self):
                return iter([42])

        for tail in [D(x=1), '\ud800', L([1]), T([1])]:
            calls = []

            def default(obj):
                calls.append(obj)
                return len(calls)

            value = object()
            result = json.loads(json.dumps([value, tail], default=default, ensure_ascii=False))
            self.assertEqual(calls, [value])
            self.assertEqual(result, [1, list(tail) if isinstance(tail, (L, T)) else tail])
        data = {'a': [chr(c) for c in range(32)] + ['\ud800', '😀', 10**120, -0.5]}
        for ascii_only in (True, False):
            self.assertEqual(json.loads(json.dumps(data, ensure_ascii=ascii_only)), data)
        for num in ['NaN', 'Infinity', '-Infinity']:
            self.assertEqual(json.dumps(float(num)), num)
            with self.assertRaises(ValueError):
                json.dumps(float(num), allow_nan=False)

    def test_search_and_threads(self):
        errors = []

        def check(ch):
            try:
                for n in SIZES:
                    s = ch * n + 'abc\r\nxyz\n'
                    self.assertEqual(s.find('abc'), n)
                    self.assertEqual(s.find('abc', 0, n + 2), -1)
                    self.assertEqual(s.splitlines(), [ch * n + 'abc', 'xyz'])
                    self.assertEqual(re.search('ab[cx]', s).start(), n)
                    self.assertEqual(re.search('[axz]', s).start(), n)
                    self.assertEqual(json.loads(json.dumps([s])), [s])
            except BaseException as e:
                errors.append(repr(e))

        threads = [threading.Thread(target=check, args=(ch,)) for ch in 'qé漢😀']
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertFalse(errors, errors)

    def test_worker_gc(self):
        script = self.root / 'cycle.py'
        script.write_text("""import gc
gc.disable()
class C:
    def __del__(self):
        print('collected')
c = C()
c.c = c
del c
""")
        rows = [json.dumps(dict(id=i, mode='exec', file=str(script))) for i in range(1, 10)]
        p = subprocess.run([sys.executable, '--btest-worker'], capture_output=True,
                           input='\n'.join(rows) + '\n', text=True, check=True)
        replies = [json.loads(line) for line in p.stdout.splitlines()]
        self.assertEqual([r['id'] for r in replies], list(range(1, 10)))
        self.assertTrue(all(r['ok'] for r in replies))
        self.assertIn('collected', replies[7]['stdout'])


if __name__ == '__main__':
    unittest.main()
