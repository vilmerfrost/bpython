# _thread._count() once the function of a finished thread is gone.
import _thread
import os
import threading
import time
import weakref
import warnings

warnings.simplefilter("ignore", DeprecationWarning)


def once():
    """How many too many threads are counted after a thread's last sign."""
    orig = _thread._count()
    gate = _thread.allocate_lock()
    gate.acquire()
    started = []
    done = []

    def task():
        started.append(None)
        gate.acquire()
        gate.release()

    def last_sign(_):
        # Stay busy after the signal. An exit that lowers the count only after
        # this callback is then caught every time, not once in 1000 runs.
        done.append(None)
        end = time.perf_counter() + 0.002
        while time.perf_counter() < end:
            pass

    _thread.start_new_thread(task, ())
    while not started:
        time.sleep(0.0001)
    assert _thread._count() == orig + 1
    ref = weakref.ref(task, last_sign)
    del task
    gate.release()
    while not done:
        pass
    left = _thread._count()
    while _thread._count() != orig:
        time.sleep(0.0001)
    return left - orig


print("still counted", sum(once() for _ in range(20)))

# Joined threads leave the count, and it never goes below zero.
for _ in range(50):
    ts = [threading.Thread(target=int) for _ in range(4)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    assert 0 <= _thread._count() <= 4
deadline = time.monotonic() + 10
while _thread._count() and time.monotonic() < deadline:
    time.sleep(0.0001)
print("count", _thread._count())


# A finalizer of the function may fork. The thread that runs it is the only
# one in the child, and it must not leave the count twice.
class Forks:
    def __call__(self):
        pass

    def __del__(self):
        pid = os.fork()
        if pid == 0:
            os._exit(0 if 0 <= _thread._count() <= 1 else 3)
        status.append(os.waitpid(pid, 0)[1])


status = []
_thread.start_new_thread(Forks(), ())
while not status:
    time.sleep(0.001)
while _thread._count():
    time.sleep(0.001)
print("fork", status, _thread._count())
