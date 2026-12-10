import csv
import io
import json
import os
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest import mock

from orca import cache, fleet, ingest, layout


def setUpModule():
    # orca writes its products under the current directory by default: run this module from
    # an empty one, never from the source tree.
    here = os.getcwd()
    work = tempfile.TemporaryDirectory()
    os.chdir(work.name)
    unittest.addModuleCleanup(work.cleanup)
    unittest.addModuleCleanup(os.chdir, here)


def write_collection(d, stem, computer, archive):
    doc = {"dfir-orc": {"outcome": {"id": "{%s}" % computer, "computer_name": computer,
                                    "timestamp": "20260101_000000",
                                    "log": {"file": {"name": stem + ".log"}},
                                    "outline": {"file": {"name": stem + "_Outline.json"}},
                                    "command_set": [{"name": "General",
                                                     "archive": {"name": archive}}]}}}
    with open(os.path.join(d, stem + "_Outcome.json"), "w", encoding="utf-8") as f:
        json.dump(doc, f)
    with open(os.path.join(d, archive), "wb") as f:
        f.write(b"7z\xbc\xaf\x27\x1c")


def seven_zip():
    """fleet unseals before it groups, which needs 7z to be findable; none is installed here."""
    return mock.patch.object(fleet.sevenzip, "find_7z", return_value="7z")


class TestRunFleet(unittest.TestCase):
    def test_every_collection_is_ingested_once(self):
        with tempfile.TemporaryDirectory() as d:
            write_collection(d, "ORC_A", "a.lab", "ORC_A_General.7z")
            write_collection(d, "ORC_B", "b.lab", "ORC_B_General.7z")

            with seven_zip(), mock.patch.object(
                    fleet.cache, "ensure_dataset",
                    side_effect=lambda src, out, **kw: os.path.join(d, "ds")) as ens, \
                    redirect_stdout(io.StringIO()):
                code = fleet.run_fleet(d)

            self.assertEqual(code, 0)
            self.assertEqual(ens.call_count, 2)
            got = [call.kwargs["collection"].computer_name for call in ens.call_args_list]
            self.assertEqual(got, ["a.lab", "b.lab"])

    def test_one_failing_host_does_not_stop_the_others(self):
        with tempfile.TemporaryDirectory() as d:
            write_collection(d, "ORC_A", "a.lab", "ORC_A_General.7z")
            write_collection(d, "ORC_B", "b.lab", "ORC_B_General.7z")

            def flaky(src, out, **kw):
                if kw["collection"].computer_name == "a.lab":
                    raise RuntimeError("archive is truncated")
                return os.path.join(d, "ds-b")

            printed = io.StringIO()
            with seven_zip(), mock.patch.object(fleet.cache, "ensure_dataset", side_effect=flaky), \
                    redirect_stdout(printed):
                code = fleet.run_fleet(d)

            self.assertEqual(code, 1)
            self.assertIn("a.lab", printed.getvalue())
            self.assertIn("archive is truncated", printed.getvalue())

    def test_a_directory_with_no_collection_is_an_error(self):
        """Review Focus 3: zero hosts must not read as a clean fleet."""
        with tempfile.TemporaryDirectory() as d:
            with seven_zip(), self.assertRaises(RuntimeError) as caught, \
                    redirect_stdout(io.StringIO()):
                fleet.run_fleet(d)
            self.assertIn("no collection", str(caught.exception))

    def test_the_error_names_the_subdirectory_holding_the_collections(self):
        """A run delivered into '<run>\\output', with datasets already beside it: the datasets
        hold a copy of their Outcome and archives and are not offered as collections."""
        with tempfile.TemporaryDirectory() as d:
            output = os.path.join(d, "output")
            os.makedirs(output)
            with open(os.path.join(output, "ORC_A_Outcome.json.7z.p7b"), "wb") as f:
                f.write(b"sealed")
            dataset = os.path.join(d, "a.lab_20260101_000000")
            os.makedirs(layout.orca_dir(dataset))
            write_collection(dataset, "ORC_A", "a.lab", "ORC_A_General.7z")

            with seven_zip(), self.assertRaises(RuntimeError) as caught, \
                    redirect_stdout(io.StringIO()):
                fleet.run_fleet(d)
            self.assertIn(f"there is one in '{output}'", str(caught.exception))
            self.assertNotIn(dataset, str(caught.exception))

    def test_a_sealed_fleet_is_unsealed_before_it_is_grouped(self):
        """Review Focus 6: grouping first would find no Outcome and one unnamed collection."""
        with tempfile.TemporaryDirectory() as d:
            for stem in ("ORC_A", "ORC_B"):
                with open(os.path.join(d, stem + "_Outcome.json.7z.p7b"), "wb") as f:
                    f.write(b"sealed")
                with open(os.path.join(d, stem + "_General.7z.p7b"), "wb") as f:
                    f.write(b"x")

            def unseal(sealed, target, seven, private_key=None, cms_backend=None):
                stem = os.path.basename(sealed).split("_Outcome")[0]
                write_collection(os.path.dirname(target), stem, stem.lower() + ".lab",
                                 stem + "_General.7z.p7b")
                return target

            with seven_zip(), mock.patch.object(fleet.ingest, "unseal_one", unseal), \
                    mock.patch.object(fleet.cache, "ensure_dataset",
                                      side_effect=lambda src, out, **kw: os.path.join(d, "ds")) as ens, \
                    redirect_stdout(io.StringIO()):
                fleet.run_fleet(d)

            got = sorted(call.kwargs["collection"].computer_name for call in ens.call_args_list)
            self.assertEqual(got, ["orc_a.lab", "orc_b.lab"])
            # A fleet's datasets go under 'hosts', so its top level stays a few entries.
            self.assertEqual({call.kwargs["group"] for call in ens.call_args_list}, {"hosts"})

    def test_a_sealed_fleet_given_out_keeps_its_unsealed_outcomes(self):
        """Every host of an encrypted fleet with --out failed on its own Outcome ('No such
        file'): each host's ingest moves the scratch base to --out, which cleared the scratch the
        Outcomes had just been unsealed into."""
        with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as out:
            with open(os.path.join(d, "ORC_A_Outcome.json.7z.p7b"), "wb") as f:
                f.write(b"sealed")
            with open(os.path.join(d, "ORC_A_General.7z.p7b"), "wb") as f:
                f.write(b"x")

            def unseal(sealed, target, seven, private_key=None, cms_backend=None):
                write_collection(os.path.dirname(target), "ORC_A", "a.lab", "ORC_A_General.7z.p7b")
                return target

            seen = []

            def ingest_like(src, out_dir, **kw):
                fleet.scratch.use(out_dir)  # what ingest.run_ingest does first
                seen.append(os.path.exists(kw["collection"].outcome_path))
                return os.path.join(out, "ds")

            self.addCleanup(fleet.scratch.use, None)
            with seven_zip(), mock.patch.object(fleet.ingest, "unseal_one", unseal), \
                    mock.patch.object(fleet.cache, "ensure_dataset", side_effect=ingest_like), \
                    mock.patch.object(fleet, "write_database", return_value=True), \
                    redirect_stdout(io.StringIO()):
                code = fleet.run_fleet(d, out)

            self.assertEqual(code, 0)
            self.assertEqual(seen, [True])

    def test_a_second_run_ingests_only_what_changed(self):
        """Spec test 8: resume is the cache doing its job, host by host."""
        with tempfile.TemporaryDirectory() as d:
            write_collection(d, "ORC_A", "a.lab", "ORC_A_General.7z")
            write_collection(d, "ORC_B", "b.lab", "ORC_B_General.7z")
            calls = []

            def fake_ingest(source, out_dir, **kwargs):
                calls.append(kwargs["collection"].computer_name)
                os.makedirs(layout.orca_dir(out_dir), exist_ok=True)
                with open(layout.products_path(out_dir), "w", encoding="utf-8") as f:
                    f.write(layout.ORCA_DIR + "\n")
                cache.write_marker(out_dir, source, kwargs["cache_key"], {})

            with seven_zip(), mock.patch.object(cache.ingest, "run_ingest", fake_ingest), \
                    redirect_stdout(io.StringIO()):
                fleet.run_fleet(d)
                fleet.run_fleet(d)
                with open(os.path.join(d, "ORC_B_General.7z"), "ab") as f:
                    f.write(b"more")
                fleet.run_fleet(d)

            # Sorted: hosts run side by side and finish in either order.
            self.assertEqual(sorted(calls), ["a.lab", "b.lab", "b.lab"])


class TestCoverage(unittest.TestCase):
    def _read(self, path):
        with open(path, newline="", encoding="utf-8") as f:
            return list(csv.DictReader(f))

    def test_a_host_missing_a_table_another_host_has_is_named(self):
        with tempfile.TemporaryDirectory() as d:
            a, b = os.path.join(d, "ds-a"), os.path.join(d, "ds-b")
            os.makedirs(a, exist_ok=True)
            os.makedirs(b, exist_ok=True)
            ca = ingest.Collection(os.path.join(d, "ORC_A_Outcome.json"), [], "a.lab", "{A}", "T")
            cb = ingest.Collection(os.path.join(d, "ORC_B_Outcome.json"), [], "b.lab", "{B}", "T")
            result = fleet.FleetResult([(ca, a), (cb, b)], [])

            tables = {a: ["autoruns", "NTFSInfo"], b: ["NTFSInfo"]}
            where = os.path.join(d, fleet.FLEET_DIR)
            with mock.patch.object(fleet.fleetdb, "dataset_families",
                                      side_effect=lambda p: dict.fromkeys(tables[p], [])), \
                    mock.patch.object(fleet.layout, "skipped", return_value={}):
                fleet.write_coverage(where, [ca, cb], result)

            rows = self._read(os.path.join(where, "coverage.csv"))
            self.assertEqual(rows, [{"OrcComputerName": "b.lab", "table": "autoruns",
                                     "status": "missing"}])

    def test_a_skipped_table_is_recorded_as_skipped(self):
        with tempfile.TemporaryDirectory() as d:
            a = os.path.join(d, "ds-a")
            os.makedirs(a, exist_ok=True)
            ca = ingest.Collection(os.path.join(d, "ORC_A_Outcome.json"), [], "a.lab", "{A}", "T")
            result = fleet.FleetResult([(ca, a)], [])

            where = os.path.join(d, fleet.FLEET_DIR)
            with mock.patch.object(fleet.layout, "table_names", return_value=["NTFSInfo"]), \
                    mock.patch.object(fleet.layout, "skipped",
                                      return_value={"USNInfo": "7z extract failed"}):
                fleet.write_coverage(where, [ca], result)

            rows = self._read(os.path.join(where, "coverage.csv"))
            self.assertEqual(rows, [{"OrcComputerName": "a.lab", "table": "USNInfo",
                                     "status": "skipped"}])

    def test_an_incomplete_table_is_a_gap_by_its_note_and_listed_first(self):
        """The XP hosts of 10.4.1-005 wrote no header for any table: present, so never
        'missing', and nothing in the fleet's record said so."""
        with tempfile.TemporaryDirectory() as d:
            a = os.path.join(d, "ds-a")
            os.makedirs(a, exist_ok=True)
            ca = ingest.Collection(os.path.join(d, "ORC_A_Outcome.json"), [], "a.lab", "{A}", "T")
            result = fleet.FleetResult([(ca, a)], [])
            ingest.write_notes([("NTFSInfo", ingest.HEADERLESS_NOTE),
                                ("I30Info", "rows rejected: 1 kept in .orca\\rejected\\I30Info.csv")],
                               a)

            where = os.path.join(d, fleet.FLEET_DIR)
            with mock.patch.object(fleet.layout, "table_names", return_value=["NTFSInfo"]), \
                    mock.patch.object(fleet.layout, "skipped",
                                      return_value={"USNInfo": "7z extract failed"}):
                fleet.write_coverage(where, [ca], result)

            rows = self._read(os.path.join(where, "coverage.csv"))
            self.assertEqual([(r["table"], r["status"]) for r in rows],
                             [("I30Info", "rows rejected"), ("NTFSInfo", "no header"),
                              ("USNInfo", "skipped")])

    def test_hosts_csv_carries_the_denominator_including_failures(self):
        with tempfile.TemporaryDirectory() as d:
            a = os.path.join(d, "ds-a")
            os.makedirs(a, exist_ok=True)
            good = ingest.Collection(os.path.join(d, "ORC_A_Outcome.json"), [],
                                     "a.lab", "{A}", "T")
            bad = ingest.Collection(os.path.join(d, "ORC_B_Outcome.json"), [],
                                    "b.lab", "{B}", "T")
            result = fleet.FleetResult([(good, a)], [(bad, "archive is truncated")])

            where = os.path.join(d, fleet.FLEET_DIR)
            with mock.patch.object(fleet.layout, "table_names", return_value=[]), \
                    mock.patch.object(fleet.layout, "skipped", return_value={}):
                fleet.write_coverage(where, [good, bad], result)

            rows = self._read(os.path.join(where, "hosts.csv"))
            self.assertEqual([r["OrcComputerName"] for r in rows], ["a.lab", "b.lab"])
            self.assertEqual([r["status"] for r in rows], ["ingested", "failed"])
            self.assertEqual(rows[1]["dataset"], "")
            self.assertEqual(rows[1]["error"], "archive is truncated")

    def test_hosts_csv_names_a_dataset_relative_to_the_fleet(self):
        """A fleet moved to another disk or machine must still name its own datasets."""
        with tempfile.TemporaryDirectory() as d:
            a = os.path.join(d, "ds-a")
            os.makedirs(a, exist_ok=True)
            good = ingest.Collection(os.path.join(d, "ORC_A_Outcome.json"), [],
                                     "a.lab", "{A}", "T")
            result = fleet.FleetResult([(good, a)], [])

            where = os.path.join(d, fleet.FLEET_DIR)
            with mock.patch.object(fleet.layout, "table_names", return_value=[]),                     mock.patch.object(fleet.layout, "skipped", return_value={}):
                fleet.write_coverage(where, [good], result)

            rows = self._read(os.path.join(where, "hosts.csv"))
            self.assertEqual(rows[0]["dataset"], "ds-a")
            self.assertEqual(fleet.dataset_of(rows[0], where), os.path.normpath(a))

    def test_the_same_host_twice_is_two_rows_with_their_own_gaps(self):
        """Review Focus 1: two runs of one host are two denominators, not one overwritten."""
        with tempfile.TemporaryDirectory() as d:
            one, two = os.path.join(d, "ds-1"), os.path.join(d, "ds-2")
            os.makedirs(one, exist_ok=True)
            os.makedirs(two, exist_ok=True)
            c1 = ingest.Collection(os.path.join(d, "ORC_1_Outcome.json"), [], "a.lab", "{1}", "T1")
            c2 = ingest.Collection(os.path.join(d, "ORC_2_Outcome.json"), [], "a.lab", "{2}", "T2")
            result = fleet.FleetResult([(c1, one), (c2, two)], [])

            tables = {one: ["autoruns"], two: []}
            where = os.path.join(d, fleet.FLEET_DIR)
            with mock.patch.object(fleet.fleetdb, "dataset_families",
                                      side_effect=lambda p: dict.fromkeys(tables[p], [])), \
                    mock.patch.object(fleet.layout, "skipped", return_value={}):
                fleet.write_coverage(where, [c1, c2], result)

            hosts = self._read(os.path.join(where, "hosts.csv"))
            self.assertEqual([r["OrcRunId"] for r in hosts], ["{1}", "{2}"])
            rows = self._read(os.path.join(where, "coverage.csv"))
            self.assertEqual(rows, [{"OrcComputerName": "a.lab", "table": "autoruns",
                                     "status": "missing"}])


class TestFleetRecordPlace(unittest.TestCase):
    def test_the_record_is_fleets_own_orca_directory(self):
        self.assertEqual(fleet.FLEET_DIR, os.path.join("fleet", ".orca"))

    def test_the_fleet_root_is_two_levels_above_the_record(self):
        self.assertEqual(fleet.fleet_root(os.path.join(r"C:\out", fleet.FLEET_DIR)), r"C:\out")


class TestDatasetPaths(unittest.TestCase):
    def test_a_relative_dataset_is_under_the_fleet_directory(self):
        where = os.path.join(r"C:\fleet", fleet.FLEET_DIR)
        self.assertEqual(fleet.dataset_of({"dataset": "ORC_A"}, where), r"C:\fleet\ORC_A")

    def test_an_absolute_dataset_on_another_drive_is_kept(self):
        where = os.path.join(r"C:\fleet", fleet.FLEET_DIR)
        self.assertEqual(fleet.dataset_of({"dataset": r"D:\old\ORC_A"}, where), r"D:\old\ORC_A")

    def test_a_failed_host_has_no_dataset(self):
        self.assertEqual(fleet.dataset_of({"dataset": ""}, fleet.FLEET_DIR), "")

    def test_a_dataset_on_another_drive_is_stored_absolute(self):
        self.assertEqual(fleet.stored_dataset(r"D:\out\ORC_A", r"C:\fleet"), r"D:\out\ORC_A")

    def test_a_dataset_under_the_fleet_is_stored_relative(self):
        self.assertEqual(fleet.stored_dataset(r"C:\fleet\ORC_A", r"C:\fleet"), "ORC_A")


class TestCoverageByFamily(unittest.TestCase):
    def test_another_hosts_volume_is_not_missing(self):
        """On the sample, every host was 'missing' every other host's NTFSInfo_<volume>."""
        with tempfile.TemporaryDirectory() as d:
            result = fleet.FleetResult([], [])
            for host, volume in (("a.lab", "0x4e10"), ("b.lab", "0x2244")):
                dataset = os.path.join(d, host)
                name = f"NTFSInfo_00000000_DiskInterface_{volume}_"
                write_dataset(dataset, {name: name + ".csv", "autoruns": "autoruns.csv"})
                collection = ingest.Collection(None, [], host, "{%s}" % host, "T")
                result.ingested.append((collection, dataset))
            os.remove(os.path.join(d, "b.lab", "autoruns.parquet"))

            rows = fleet.coverage_rows(result)

        self.assertEqual(rows, [["b.lab", "autoruns", "missing"]])

    def test_a_skipped_table_is_not_also_missing(self):
        with tempfile.TemporaryDirectory() as d:
            result = fleet.FleetResult([], [])
            for host in ("a.lab", "b.lab"):
                dataset = os.path.join(d, host)
                write_dataset(dataset, {"AD_computers": "AD_computers.csv"})
                result.ingested.append((ingest.Collection(None, [], host, host, "T"), dataset))
            os.remove(os.path.join(d, "b.lab", "AD_computers.parquet"))

            with mock.patch.object(fleet.layout, "skipped",
                                   side_effect=lambda p: {"AD_computers": "not a CSV"}
                                   if p.endswith("b.lab") else {}):
                rows = fleet.coverage_rows(result)

        self.assertEqual(rows, [["b.lab", "AD_computers", "skipped"]])


def write_dataset(dataset: str, tables: dict) -> None:
    """A dataset as ingest leaves it, as far as families care: the name-map and the parquet."""
    os.makedirs(layout.orca_dir(dataset), exist_ok=True)
    with open(layout.name_map_path(dataset), "w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(["name", "source_archive", "entry_path", "source_mtime"])
        for name, entry in tables.items():
            writer.writerow([name, "General.7z", entry, ""])
            with open(os.path.join(dataset, name + ".parquet"), "wb") as table:
                table.write(b"PAR1")


class TestCoverageLandsWithTheProducts(unittest.TestCase):
    def test_under_out_when_given(self):
        """Not in the collection directory: that is read-only on a share, and failing there
        after every host was ingested is the worst moment to fail."""
        with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as out:
            write_collection(d, "ORC_A", "a.lab", "ORC_A_General.7z")

            with seven_zip(), mock.patch.object(
                    fleet.cache, "ensure_dataset",
                    side_effect=lambda src, o, **kw: os.path.join(out, "ds")), \
                    mock.patch.object(fleet.layout, "table_names", return_value=[]), \
                    redirect_stdout(io.StringIO()):
                fleet.run_fleet(d, out)

            self.assertTrue(os.path.isfile(os.path.join(out, fleet.FLEET_DIR, "hosts.csv")))
            self.assertFalse(os.path.exists(os.path.join(d, fleet.FLEET_DIR)))


class TestParallelHosts(unittest.TestCase):
    def ingest(self, d, hosts, jobs=None):
        for stem, computer in (("ORC_A", "a.lab"), ("ORC_B", "b.lab"), ("ORC_C", "c.lab")):
            write_collection(d, stem, computer, stem + "_General.7z")

        def ensure(src, out, **kw):
            if kw["collection"].computer_name == "b.lab":
                raise RuntimeError("truncated archive")
            print(f"ingested {kw['collection'].computer_name}")
            return os.path.join(d, kw["collection"].computer_name)

        out = io.StringIO()
        with seven_zip(), mock.patch.object(fleet.cache, "ensure_dataset",
                                            side_effect=ensure) as ens, \
                mock.patch.object(fleet.os, "cpu_count", return_value=8), redirect_stdout(out):
            collections, result, _keep = fleet.ingest_collections(d, hosts=hosts, jobs=jobs)
        return collections, result, ens, out.getvalue()

    def test_results_keep_the_order_of_the_collections(self):
        with tempfile.TemporaryDirectory() as d:
            collections, result, _ens, _out = self.ingest(d, hosts=3)
            self.assertEqual([c.computer_name for c, _ in result.ingested], ["a.lab", "c.lab"])
            self.assertEqual([(c.computer_name, why) for c, why in result.failed],
                             [("b.lab", "truncated archive")])
            self.assertEqual(len(collections), 3)

    def test_every_host_shares_one_budget_of_workers(self):
        with tempfile.TemporaryDirectory() as d:
            _c, _r, ens, _out = self.ingest(d, hosts=2)
            budgets = {id(call.kwargs["slots"]) for call in ens.call_args_list}
            self.assertEqual(len(budgets), 1)
            self.assertEqual(ens.call_args_list[0].kwargs["slots"].count, 8)
            self.assertEqual({call.kwargs["jobs"] for call in ens.call_args_list}, {8})

    def test_one_host_at_a_time_takes_every_worker(self):
        with tempfile.TemporaryDirectory() as d:
            _c, _r, ens, out = self.ingest(d, hosts=1, jobs=3)
            self.assertEqual({(call.kwargs["jobs"], call.kwargs["slots"])
                              for call in ens.call_args_list}, {(3, None)})
            self.assertIn("host 2/3 (1 remaining): b.lab, ORC version unknown", out)

    def test_a_host_s_lines_are_printed_together(self):
        with tempfile.TemporaryDirectory() as d:
            _c, _r, _ens, out = self.ingest(d, hosts=3)
            lines = out.splitlines()
            index = lines.index("host 1/3 (2 remaining): a.lab, ORC version unknown")
            self.assertEqual(lines[index + 1], "ingested a.lab")
            self.assertIn("hosts 3/3", out)


if __name__ == "__main__":
    unittest.main()


class TestExpectedHosts(unittest.TestCase):
    def _list(self, d, text):
        path = os.path.join(d, "expected.txt")
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        return path

    def test_one_name_per_line_without_comments_blanks_or_repeats(self):
        with tempfile.TemporaryDirectory() as d:
            path = self._list(d, "# lab\nW2019\n\n  W2022  \nW2019\n")
            self.assertEqual(fleet.read_expected(path), ["W2019", "W2022"])

    def test_a_list_naming_no_host_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(RuntimeError):
                fleet.read_expected(self._list(d, "# nothing\n\n"))

    def test_a_short_name_matches_a_qualified_one_both_ways(self):
        found = [ingest.Collection("o", [], "DOM-DC-W2008.dom2008.lab", "{A}", "T"),
                 ingest.Collection("o", [], "w2019", "{B}", "T")]
        self.assertEqual(fleet.absent_hosts(["dom-dc-w2008", "W2019.lab.local", "WXPSP2"],
                                            found), ["WXPSP2"])
        self.assertEqual(fleet.unexpected_collections(["W2019"], found),
                         ["DOM-DC-W2008.dom2008.lab"])

    def test_an_absent_host_is_recorded_and_fails_the_run(self):
        """10.4.1-005: two machines of the list delivered nothing, and nothing said so."""
        with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as out:
            src = os.path.join(d, "in")
            os.makedirs(src)
            write_collection(src, "ORC_A", "a.lab", "ORC_A_General.7z")
            expected = self._list(d, "a\nb\n")

            with seven_zip(), mock.patch.object(
                    fleet.cache, "ensure_dataset",
                    side_effect=lambda s, o, **kw: os.path.join(out, "ds")), \
                    mock.patch.object(fleet, "write_database", return_value=True), \
                    redirect_stdout(io.StringIO()) as printed:
                code = fleet.run_fleet(src, out, expect=expected)

            self.assertEqual(code, 1)
            self.assertIn("1 of 2 expected host(s) delivered; absent: b", printed.getvalue())
            rows = fleet.read_hosts(os.path.join(out, fleet.FLEET_DIR))
            self.assertEqual([(r["OrcComputerName"], r["status"]) for r in rows],
                             [("a.lab", "ingested"), ("b", "absent")])
