import io
import threading
import unittest
from unittest import mock

from orca import engine, progress


class FakeClock:
    def __init__(self):
        self.now = 0.0

    def __call__(self):
        return self.now


class TestProgress(unittest.TestCase):
    def test_each_tenth_and_the_end_are_printed(self):
        out, clock = io.StringIO(), FakeClock()
        counter = progress.Progress("tables", 20, out=out, clock=clock)
        for _ in range(20):
            counter.started()
            counter.finished()
        lines = out.getvalue().splitlines()
        # A line every second item (a tenth of 20), the last one saying it is done.
        self.assertEqual(len(lines), 10)
        self.assertTrue(lines[-1].startswith("  tables 20/20, "))

    def test_the_interval_prints_between_tenths(self):
        out, clock = io.StringIO(), FakeClock()
        counter = progress.Progress("tables", 1000, out=out, clock=clock, interval=5.0)
        counter.started()
        counter.finished()
        self.assertEqual(out.getvalue(), "")
        clock.now = 6.0
        counter.started()
        counter.finished("NTFSInfo")
        self.assertIn("tables 2/1000 (0 running, 998 queued)", out.getvalue())
        self.assertIn("last: NTFSInfo", out.getvalue())

    def test_the_line_counts_running_duckdb(self):
        counter = progress.Progress("hosts", 4)
        counter.started()
        counter.started()
        with mock.patch.object(engine, "active_processes", return_value=6):
            self.assertEqual(counter.line(), "  hosts 0/4 (2 running, 2 queued), "
                                             "6 duckdb.exe running")

    def test_run_counted_counts_a_failing_job(self):
        out = io.StringIO()
        counter = progress.Progress("tables", 1, out=out)

        def fail():
            raise RuntimeError("bad table")

        with self.assertRaises(RuntimeError):
            progress.run_counted(counter, "bad", fail)
        self.assertEqual((counter.done, counter.running), (1, 0))


class TestSlots(unittest.TestCase):
    def test_pools_sharing_slots_never_run_more_than_the_budget(self):
        from concurrent.futures import ThreadPoolExecutor

        slots = progress.Slots(3)
        lock, state = threading.Lock(), {"now": 0, "peak": 0}
        release = threading.Event()

        def job():
            with lock:
                state["now"] += 1
                state["peak"] = max(state["peak"], state["now"])
            release.wait(0.05)
            with lock:
                state["now"] -= 1

        # Two hosts, each with a pool as wide as the whole budget.
        counters = [progress.Progress(f"h{i}", 6, out=io.StringIO()) for i in range(2)]
        with ThreadPoolExecutor(3) as host_a, ThreadPoolExecutor(3) as host_b:
            futures = [pool.submit(progress.run_counted, counter, "t", job, slots=slots)
                       for pool, counter in ((host_a, counters[0]), (host_b, counters[1]))
                       for _ in range(6)]
            for future in futures:
                future.result()
        self.assertEqual(state["peak"], 3)
        self.assertEqual([c.done for c in counters], [6, 6])


class TestActiveProcesses(unittest.TestCase):
    def test_a_duckdb_counts_while_it_runs(self):
        seen = []
        dummy = engine.DuckDbEngine("duckdb")

        def run(*args, **kwargs):
            seen.append(engine.active_processes())
            return mock.Mock(returncode=0, stderr=b"")

        with mock.patch.object(engine.subprocess, "run", run):
            dummy._run("SELECT 1")
        self.assertEqual(seen, [1])
        self.assertEqual(engine.active_processes(), 0)


class TestThreadRoutedOutput(unittest.TestCase):
    def test_a_thread_with_a_buffer_holds_its_lines(self):
        target = io.StringIO()
        router = progress.ThreadRoutedOutput(target)
        held = []

        def host():
            router.begin()
            router.write("host line\n")
            held.append(router.end())

        thread = threading.Thread(target=host)
        thread.start()
        thread.join()
        router.write("live line\n")
        self.assertEqual(held, ["host line\n"])
        self.assertEqual(target.getvalue(), "live line\n")
        router.emit(held[0])
        self.assertEqual(target.getvalue(), "live line\nhost line\n")


if __name__ == "__main__":
    unittest.main()
