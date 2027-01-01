# sum() over int generators: every way out of the native path.
import itertools
import signal
import sys

islice = itertools.islice
N = 5000


def check(name, make, count=N):
    """sum() must agree with adding one by one, and leave the same state."""
    g = make()
    got = sum(islice(g, count))
    h = make()
    want = 0
    for x in islice(h, count):
        want += x
    assert got == want and type(got) is type(want), (name, got, want)
    after = [next(g, "end"), next(g, "end")]
    assert after == [next(h, "end"), next(h, "end")], (name, after)
    a, b = g.gi_frame, h.gi_frame
    assert (a is None) == (b is None), name
    if a is not None:
        assert a.f_locals == b.f_locals, (name, a.f_locals, b.f_locals)
        assert a.f_lineno == b.f_lineno, name
    print(name, got, after)


def counter():
    i = 0
    while True:
        yield i * 2 + 1
        i += 1


def finite(n=3000):
    i = 0
    while i < n:
        yield i * 3 - 1
        i += 1


def returns():
    i = 0
    while i != 700:
        yield i
        i += 1
    return "value"


def countdown():
    n = 2000
    while n:
        yield n
        n -= 1


def local_overflow():
    i = (1 << 50) - 400
    while True:
        yield i & 7
        i += 1


def sum_overflow():
    i = 0
    while True:
        yield (1 << 49) + i
        i += 1


def negative_sum():
    i = 0
    while True:
        yield -(1 << 50) + i
        i += 1


def grows_big():
    i = 1
    while True:
        yield i
        i = i * 3 if i < 1 << 80 else 1


def alternating():
    i = 0
    while True:
        if i & 1:
            i += 3
        else:
            i += 1
        yield i


def rare_branch():
    i = 0
    while True:
        if i % 1000 == 999:
            i += 5
        yield i
        i += 1


def temporary():
    i = 0
    while True:
        t = i // 3
        u = i % -7
        yield t ^ u | (i >> 2) - ~i
        i += 1


def shifts():
    i = 0
    while True:
        yield (i << (i % 40)) >> 1
        i += 1


def flag_local():
    i = 0
    small = True
    while True:
        small = i < 2500
        yield i if small else -i
        i += 1


def inner_loop():
    i = 0
    while True:
        j = 0
        while j < 3:
            j += 1
        yield i + j
        i += 1


def two_yields():
    i = 0
    while True:
        yield i
        yield -2 * i
        i += 1


def turns_float():
    i = 0
    while True:
        yield i if i < 1000 else i + 0.5
        i += 1


def turns_bool():
    i = 0
    while True:
        yield i if i < 1000 else i > 5
        i += 1


def local_turns_float():
    i = 0
    step = 1
    while True:
        yield i // 1 if i < 900 else 7
        i += step
        if i == 900:
            step = 1.0


def sent_value():
    i = 0
    while True:
        got = yield i
        assert got is None
        i += 1


def in_try():
    i = 0
    try:
        while True:
            yield i
            i += 1
    finally:
        i = -1


for make in (counter, finite, returns, countdown, local_overflow,
             sum_overflow, negative_sum, grows_big, alternating, rare_branch,
             temporary, shifts, flag_local, inner_loop, two_yields,
             turns_float, turns_bool, local_turns_float, sent_value, in_try):
    check(make.__name__, make)
    for count in (0, 1, 63, 64, 65, 66, 700, 999, 1001):
        g, h = make(), make()
        assert sum(islice(g, count)) == sum(list(islice(h, count)))
        assert next(g, None) == next(h, None)

# Without islice, and with a start value near the machine word limit.
print(sum(finite()), sum(returns()), sum(finite(), 10))
for start in ((1 << 62) - 5, 4_000_000_000_000_000_000, -(1 << 63), 1 << 70):
    assert sum(finite(), start) == start + sum(finite())
    assert sum(islice(negative_sum(), 900), start) == (
        start + sum(list(islice(negative_sum(), 900))))

# Many short sums reuse the code that a long one compiled.
assert [sum(finite(k)) for k in range(200)] == [
    3 * (k * (k - 1) // 2) - k for k in range(200)]

# One islice, consumed in parts and with other bounds.
it = islice(counter(), 10, 3000)
head = [next(it) for _ in range(5)]
assert head + [sum(it)] == [21, 23, 25, 27, 29, 3000 ** 2 - 15 ** 2]
assert list(it) == []
assert sum(islice(counter(), 0, 3000, 7)) == sum(range(1, 6000, 14))
assert sum(islice(finite(), 100, None)) == sum(finite()) - sum(finite(100))


# An error leaves the generator finished and has the right line.
def fails(at):
    i = 0
    while True:
        yield 10 // (at - i)
        i += 1


g = fails(1500)
try:
    sum(g)
except ZeroDivisionError as e:
    tb = e.__traceback__.tb_next
    print(e, tb.tb_lineno - fails.__code__.co_firstlineno,
          tb.tb_frame.f_locals)
assert g.gi_frame is None and list(g) == []


# A name that held an object frees it at the same step as before.
class Loud:
    def __del__(self):
        log.append("freed")


def overwrites():
    i = 0
    x = Loud()
    while True:
        if i == 300:
            x = 5
        yield i
        i += 1


log = []
g = overwrites()
assert sum(islice(g, 300)) == sum(range(300)) and log == []
assert sum(islice(g, 300)) == sum(range(300, 600)) and log == ["freed"]


# Tracing that starts later sees each step.
def tracer(frame, event, arg):
    if frame.f_code is counter.__code__:
        events.append(event)
    return tracer


events = []
g = counter()
sum(islice(g, 2000))
sys.settrace(tracer)
total = sum(islice(g, 50))
sys.settrace(None)
print(total, events.count("call"), events.count("return"),
      events.count("line") >= 150)


# A signal handler can stop a sum that has no end.
class Stop(Exception):
    pass


def on_alarm(signum, frame):
    raise Stop


signal.signal(signal.SIGALRM, on_alarm)
for make in (counter, sum_overflow, alternating):
    signal.setitimer(signal.ITIMER_REAL, 0.03)
    try:
        sum(make())
    except Stop:
        print("stopped", make.__name__)
