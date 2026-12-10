"""Progress lines for long loops, and per-thread output for work run side by side.

A progress line says how far a loop is - items done of the total, how many are running and
waiting - and how many duckdb.exe processes orca has running at that moment (engine counts
them), so a fleet or an ingest that looks stuck can be told apart from one that is busy.
Lines, not a redrawn status bar: the output is often a log file or a pipe, and a carriage
return there is noise.
"""
import contextlib
import io
import sys
import threading
import time

from . import engine

# A line at most this often while items finish, plus one per tenth of the total: a 78-table
# ingest says something every few tables, a 3-table one says each.
INTERVAL_SECONDS = 5.0


class Progress:
    """'label done/total' as items start and finish, from any thread."""

    def __init__(self, label: str, total: int, *, interval: float = INTERVAL_SECONDS,
                 out=None, clock=time.monotonic):
        self.label = label
        self.total = total
        self.interval = interval
        self.out = out
        self.clock = clock
        self.done = 0
        self.running = 0
        self._lock = threading.Lock()
        self._last_time = clock()
        self._last_step = 0

    def started(self) -> None:
        with self._lock:
            self.running += 1

    def finished(self, what: str = "") -> None:
        with self._lock:
            self.done += 1
            self.running = max(0, self.running - 1)
            if not self._due():
                return
            text = self.line(what)
        print(text, file=self.out or sys.stdout, flush=True)

    def _due(self) -> bool:
        """Every item when there are few, else each tenth, or once the interval is up."""
        now = self.clock()
        step = self.done * 10 // self.total if self.total else 10
        if self.done >= self.total or step > self._last_step or now - self._last_time >= \
                self.interval:
            self._last_step = step
            self._last_time = now
            return True
        return False

    def line(self, what: str = "") -> str:
        queued = max(0, self.total - self.done - self.running)
        text = f"  {self.label} {self.done}/{self.total}"
        if self.done < self.total:
            text += f" ({self.running} running, {queued} queued)"
        text += f", {engine.active_processes()} duckdb.exe running"
        return text + (f" - last: {what}" if what else "")


class Slots:
    """A budget of table workers shared by every host of a fleet ingested side by side.

    Each host's pool is as wide as the budget, and a job takes a slot before it starts: a lone
    host - or the last big one, once the small ones are done - gets every core, and the hosts
    together never run more than 'count' duckdb at once, which is what memory is split by.
    """

    def __init__(self, count: int):
        self.count = max(1, count)
        self._semaphore = threading.BoundedSemaphore(self.count)

    def __enter__(self):
        self._semaphore.acquire()
        return self

    def __exit__(self, *exc):
        self._semaphore.release()


def run_counted(progress: Progress, what: str, function, *args, slots: Slots | None = None):
    """'function(*args)' counted by 'progress', for a pool: a job counts as running from the
    moment it holds a worker - and a slot, when the workers are shared - not when it is queued."""
    with slots if slots is not None else contextlib.nullcontext():
        progress.started()
        try:
            return function(*args)
        finally:
            progress.finished(what)


class ThreadRoutedOutput(io.TextIOBase):
    """A sys.stdout that sends each thread's writes to that thread's own buffer, if it has one.

    For hosts ingested side by side: each prints what a lone ingest prints, and interleaved
    line by line across hosts that is unreadable. A host's lines are held and printed together
    when it finishes; threads with no buffer - the one printing the fleet's progress - write
    straight through.
    """

    def __init__(self, target):
        super().__init__()
        self.target = target
        self._local = threading.local()
        self._lock = threading.Lock()

    def begin(self) -> None:
        self._local.buffer = io.StringIO()

    def end(self) -> str:
        buffer = getattr(self._local, "buffer", None)
        self._local.buffer = None
        return buffer.getvalue() if buffer is not None else ""

    def write(self, text: str) -> int:
        buffer = getattr(self._local, "buffer", None)
        if buffer is not None:
            return buffer.write(text)
        with self._lock:
            written = self.target.write(text)
        return written

    def flush(self) -> None:
        with self._lock:
            self.target.flush()

    def emit(self, text: str) -> None:
        """Write a finished host's held lines in one piece."""
        with self._lock:
            self.target.write(text)
            self.target.flush()
