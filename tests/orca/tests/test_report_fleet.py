"""orca report adapts to a fleet."""
import csv
import io
import json
import os
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest import mock

from orca import fleet, fleetdb, ingest, layout, report


def write_outcome(directory: str, host: str, run_id: str) -> None:
    os.makedirs(directory, exist_ok=True)
    document = {"dfir-orc": {"outcome": {
        "computer_name": host, "id": run_id, "start": "2026-09-25T14:41:27Z",
        "end": "2026-09-25T14:48:14Z", "command_set": []}}}
    with open(os.path.join(directory, f"ORC_{host}_20260925_144127_Outcome.json"), "w",
              encoding="utf-8") as f:
        json.dump(document, f)


def write_dataset(directory: str, host: str, run_id: str, tables: int = 0) -> str:
    """A dataset as ingest leaves it, as far as report reads it: the Outcome copy and the timing."""
    write_outcome(directory, host, run_id)
    os.makedirs(layout.orca_dir(directory), exist_ok=True)
    with open(layout.timing_path(directory), "w", encoding="utf-8") as f:
        f.write("kind,name,rows,bytes,seconds\n")
        for i in range(tables):
            f.write(f"parquet,Table{i},10,100,0.1\n")
    return directory


def write_fleet(root: str, rows: list, coverage: list = ()) -> None:
    where = os.path.join(root, fleet.FLEET_DIR)
    os.makedirs(where, exist_ok=True)
    for name, columns, content in ((fleet.HOSTS_FILE, fleet.HOST_COLUMNS, rows),
                                   (fleet.COVERAGE_FILE, fleet.COVERAGE_COLUMNS, coverage)):
        with open(os.path.join(where, name), "w", newline="", encoding="utf-8") as f:
            writer = csv.writer(f)
            writer.writerow(columns)
            writer.writerows(content)


class FleetCase(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.TemporaryDirectory()
        self.addCleanup(self.root.cleanup)
        self.dir = self.root.name
        # report looks in the current directory for a collection's datasets: give it its own.
        self.cwd = tempfile.TemporaryDirectory()
        self.addCleanup(self.cwd.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.cwd.name)

    def invoke(self, paths, **kwargs) -> str:
        out = io.StringIO()
        with redirect_stdout(out):
            report.run_report(paths, **kwargs)
        return out.getvalue()

    def fleet(self, failed: bool = True) -> None:
        """Two hosts ingested into the fleet directory, a third that failed."""
        a = write_dataset(os.path.join(self.dir, "ORC_A"), "a.lab", "{A}", tables=2)
        b = write_dataset(os.path.join(self.dir, "ORC_B"), "b.lab", "{B}", tables=1)
        rows = [["a.lab", "{A}", a, "ingested", ""], ["b.lab", "{B}", b, "ingested", ""]]
        if failed:
            rows.append(["c.lab", "{C}", "", "failed", "archive is truncated"])
        write_fleet(self.dir, rows, [["b.lab", "autoruns", "missing"]])


class TestFleetDirectory(FleetCase):
    def test_its_datasets_are_reported_without_recurse(self):
        self.fleet(failed=False)
        lines = self.invoke([self.dir], one_line=True).strip().splitlines()
        self.assertEqual([line.split(":")[0] for line in lines], ["a.lab", "b.lab"])
        self.assertIn("tables=2", lines[0])

    def test_a_relative_dataset_is_read_from_the_fleet_directory(self):
        """What a moved fleet looks like: hosts.csv names its datasets relative to itself."""
        write_dataset(os.path.join(self.dir, "ORC_A"), "a.lab", "{A}", tables=2)
        write_fleet(self.dir, [["a.lab", "{A}", "ORC_A", "ingested", ""]])
        lines = self.invoke([self.dir], one_line=True).strip().splitlines()
        self.assertEqual(lines, [line for line in lines if "tables=2" in line])
        self.assertEqual([line.split(":")[0] for line in lines], ["a.lab"])

    def test_a_failed_host_is_a_host_in_every_shape(self):
        self.fleet()
        lines = self.invoke([self.dir], one_line=True).strip().splitlines()
        self.assertEqual(lines[-1], "c.lab: ok=False ingest=failed")

        hosts = json.loads(self.invoke([self.dir], as_json=True))
        failed = [h for h in hosts if h["host"] == "c.lab"][0]
        self.assertEqual((failed["ok"], failed["ingest"]), (False, "failed"))
        self.assertIn("archive is truncated", failed["error"])
        self.assertEqual([h for h in hosts if h["host"] == "b.lab"][0]["coverage_gaps"],
                         ["missing autoruns"])

        text = self.invoke([self.dir])
        self.assertIn("fleet: 3 collection(s), 2 ingested, 1 failed", text)
        self.assertIn("c.lab: ingest failed: archive is truncated", text)
        self.assertIn("  coverage gaps (1 table(s)):\n    autoruns: missing on 1: b.lab", text)

    def test_an_absent_host_is_a_host_and_not_a_collection(self):
        """--expect: a host that delivered nothing has no dataset to re-make; 'dataset missing,
        re-run orca fleet' would send the reader the wrong way."""
        write_dataset(os.path.join(self.dir, "ORC_A"), "a.lab", "{A}", tables=1)
        write_fleet(self.dir, [["a.lab", "{A}", "ORC_A", "ingested", ""],
                               ["WXPSP2", "", "", fleet.ABSENT, "expected, no collection found"]])

        text = self.invoke([self.dir])
        self.assertIn("fleet: 1 collection(s), 1 ingested, 0 failed, 1 expected host(s) absent",
                      text)
        self.assertIn("WXPSP2: absent: expected, no collection found", text)
        self.assertNotIn("re-run orca fleet", text)
        lines = self.invoke([self.dir], one_line=True).strip().splitlines()
        self.assertEqual(lines[-1], "WXPSP2: ok=False ingest=absent")

    def test_an_ignored_gap_is_passed_over_and_counted(self):
        self.fleet(failed=False)
        write_fleet(self.dir, [["a.lab", "{A}", os.path.join(self.dir, "ORC_A"), "ingested", ""],
                               ["b.lab", "{B}", os.path.join(self.dir, "ORC_B"), "ingested", ""]],
                    [["a.lab", "DNS_records", "missing"], ["b.lab", "autoruns", "missing"],
                     ["b.lab", "AD_computers", "skipped"]])

        text = self.invoke([self.dir], ignore_patterns=["DNS_records,AD_*"])

        self.assertIn("  coverage gaps (1 of 3 table(s), 2 ignored):\n"
                      "    autoruns: missing on 1: b.lab", text)
        self.assertNotIn("DNS_records", text)
        self.assertNotIn("AD_computers", text)
        hosts = json.loads(self.invoke([self.dir], as_json=True,
                                       ignore_patterns=["DNS_records,AD_*"]))
        self.assertEqual([h["coverage_gaps"] for h in hosts], [[], ["missing autoruns"]])

    def test_a_dataset_that_is_gone_is_named(self):
        self.fleet(failed=False)
        write_fleet(self.dir, [["a.lab", "{A}", os.path.join(self.dir, "ORC_A"), "ingested", ""],
                               ["z.lab", "{Z}", os.path.join(self.dir, "gone"), "ingested", ""]])
        self.assertIn("z.lab: ok=False ingest=missing",
                      self.invoke([self.dir], one_line=True))

    def test_a_host_reported_anyway_is_not_also_missing(self):
        """A record from another machine names paths that do not exist here."""
        self.fleet(failed=False)
        write_fleet(self.dir, [["a.lab", "{A}", "C:/elsewhere/ORC_A", "ingested", ""]])
        output = self.invoke([self.dir], recurse=True, one_line=True)
        self.assertNotIn("ingest=missing", output)
        self.assertIn("a.lab:", output)

    def test_no_path_is_the_current_directory(self):
        self.fleet(failed=False)
        os.chdir(self.dir)
        self.assertEqual(len(self.invoke([], one_line=True).strip().splitlines()), 2)


class TestFleetDatabase(FleetCase):
    def test_fleet_duckdb_names_its_fleet(self):
        self.fleet(failed=False)
        database = os.path.join(self.dir, fleetdb.DATABASE_NAME)
        open(database, "wb").close()
        self.assertEqual(len(self.invoke([database], one_line=True).strip().splitlines()), 2)

    def test_another_file_is_refused(self):
        other = os.path.join(self.dir, "notes.txt")
        open(other, "wb").close()
        with self.assertRaisesRegex(RuntimeError, "no such directory"):
            self.invoke([other])


class TestCollectionIsIngested(FleetCase):
    """A collection is handed to ingest - or its current dataset reused - and the report is
    read from the dataset (§8 of the dataset layout spec)."""

    def setUp(self):
        super().setUp()
        self.calls = []
        self.failures = []

        def ingest_collections(directory, out=None, **options):
            self.calls.append((directory, options))
            ingested = []
            for path in ingest.find_outcome_jsons(directory):
                host, run_id, _stamp = ingest.outcome_identity(path)
                dataset = write_dataset(os.path.join(self.cwd.name, "ds-" + host), host, run_id,
                                        tables=3)
                ingested.append((ingest.Collection(path, [], host, run_id, ""), dataset))
            failed = [(ingest.Collection(None, [], who, "", ""), why)
                      for who, why in self.failures]
            return [], fleet.FleetResult(ingested, failed), directory

        patch = mock.patch.object(report._fleet, "ingest_collections", ingest_collections)
        patch.start()
        self.addCleanup(patch.stop)

    def collection(self) -> str:
        directory = os.path.join(self.dir, "collect")
        write_outcome(directory, "a.lab", "{A}")
        return directory

    def test_a_collection_is_reported_from_the_dataset_ingest_gives(self):
        self.assertIn("tables=3", self.invoke([self.collection()], one_line=True))
        self.assertEqual(len(self.calls), 1)

    def test_a_dataset_elsewhere_is_reused_rather_than_ingested_again(self):
        self.invoke([self.collection()], one_line=True)
        self.assertTrue(self.calls[0][1]["elsewhere"])

    def test_the_ingest_options_reach_the_ingest(self):
        self.invoke([self.collection()], one_line=True, private_key="k.pem", password="S3cret",
                    at_input=True, strict=True, refresh=True, jobs=3)
        options = self.calls[0][1]
        self.assertEqual((options["private_key"], options["password"], options["at_input"],
                          options["strict"], options["refresh"], options["jobs"]),
                         ("k.pem", "S3cret", True, True, True, 3))

    def test_a_dataset_is_read_as_it_is(self):
        dataset = write_dataset(os.path.join(self.dir, "ORC_A"), "a.lab", "{A}", tables=2)
        self.assertIn("tables=2", self.invoke([dataset], one_line=True))
        self.assertEqual(self.calls, [])

    def test_list_on_a_plain_outcome_ingests_nothing(self):
        self.invoke([self.collection()], list_commands=True)
        self.assertEqual(self.calls, [])

    def test_list_on_a_sealed_outcome_unseals_it_and_ingests_nothing(self):
        directory = os.path.join(self.dir, "sealed")
        os.makedirs(directory)
        open(os.path.join(directory, "ORC_A_Outcome.json.7z.p7b"), "wb").close()

        def unseal(dirs, work, *args):
            write_outcome(work, "a.lab", "{A}")
            return {directory: work}

        with mock.patch.object(report, "unsealed_sidecar_dirs", side_effect=unseal) as unsealed:
            self.invoke([directory], list_commands=True)

        self.assertEqual(self.calls, [])
        self.assertEqual(unsealed.call_args.args[0], [directory])

    def test_the_outcome_view_alone_ingests_nothing(self):
        self.invoke([self.collection()], views=["outcome"])
        self.assertEqual(self.calls, [])

    def test_a_view_that_reads_the_logs_ingests(self):
        self.invoke([self.collection()], views=["outcome", "log"])
        self.assertEqual(len(self.calls), 1)

    def test_loose_archives_are_ingested_only_where_named(self):
        """Under --recurse they could be a dataset's kept archives or an expanded tree's."""
        loose = os.path.join(self.dir, "loose")
        os.makedirs(loose)
        open(os.path.join(loose, "ORC_X_General.7z"), "wb").close()
        self.collection()

        self.invoke([self.dir], recurse=True, one_line=True)
        self.assertNotIn(loose, [directory for directory, _ in self.calls])

        self.calls.clear()
        with self.assertRaises(RuntimeError):     # the fake ingests nothing from it
            self.invoke([loose], one_line=True)
        self.assertEqual([directory for directory, _ in self.calls], [loose])

    def test_a_collection_that_could_not_be_ingested_is_a_host_in_every_shape(self):
        self.failures.append(("b.lab", "archive is truncated"))
        collection = self.collection()

        self.assertIn("b.lab: ok=False ingest=failed", self.invoke([collection], one_line=True))
        hosts = json.loads(self.invoke([collection], as_json=True))
        self.assertIn({"host": "b.lab", "ok": False, "ingest": "failed",
                       "error": "archive is truncated"}, hosts)
        self.assertIn("b.lab: archive is truncated", self.invoke([collection]))

    def test_what_ingest_prints_stays_off_the_report(self):
        def chatty(directory, out=None, **options):
            print("ingesting something")
            return [], fleet.FleetResult([], []), directory

        with mock.patch.object(report._fleet, "ingest_collections", chatty), \
                mock.patch("sys.stderr", io.StringIO()) as stderr, \
                self.assertRaises(RuntimeError):
            self.invoke([self.collection()], as_json=True)
        self.assertIn("ingesting something", stderr.getvalue())

    def test_a_plain_collection_report_has_no_fleet_block(self):
        self.assertNotIn("fleet:", self.invoke([self.collection()]))


def command(host, command, tool, code, command_set="General"):
    return {"computer_name": host, "command_set": command_set, "command": command,
            "tool": tool, "exit_code": str(code), "ok": "true" if code == 0 else "false"}


class TestFailuresByTool(unittest.TestCase):
    ROWS = [command("h1", "GetHives", "GetThis", 1),
            command("h2", "GetHives", "GetThis", 1),
            command("h3", "GetHives", "GetThis", 0),
            command("h3", "Autoruns", None, 5, "Persistence"),
            command("h1", "NTFSInfo", "NTFSInfo", 0)]

    def test_failures_are_grouped_by_tool_then_command(self):
        grouped = report.failures_by_tool(self.ROWS)
        self.assertEqual(grouped, {"GetThis": {("General/GetHives", "0x00000001"): ["h1", "h2"]},
                                   "Autoruns": {("Persistence/Autoruns", "0x00000005"): ["h3"]}})

    def test_ignored_commands_are_left_out(self):
        self.assertNotIn("Autoruns", report.failures_by_tool(self.ROWS, ["Persistence"]))

    def test_the_most_widespread_tool_comes_first(self):
        text = report.render_failures_by_tool(self.ROWS)
        self.assertEqual(text.splitlines(), [
            "failures by tool (3 failed command(s) on 3 host(s))",
            "  GetThis: 2 host(s)",
            "    General/GetHives exit 0x00000001 on 2: h1, h2",
            "  Autoruns: 1 host(s)",
            "    Persistence/Autoruns exit 0x00000005 on 1: h3"])

    def test_a_long_host_list_is_counted(self):
        rows = [command(f"h{i:02}", "GetHives", "GetThis", 1) for i in range(10)]
        self.assertIn(", +2 more", report.render_failures_by_tool(rows))

    def test_nothing_failed_says_nothing(self):
        self.assertEqual(report.render_failures_by_tool([command("h1", "X", "X", 0)]), "")


def said(host, log, *texts, view="error"):
    """A host report holding only what one message view reads."""
    return {"host": host, view: {"messages": [{"log": log, "message": text} for text in texts]}}


class TestMessagesByText(unittest.TestCase):
    CDROM = "Could not open Location '\\\\.\\CdRom{0}' [0x800704b0: The device name is invalid.]"

    def test_quoted_text_and_guids_are_starred_and_codes_kept(self):
        self.assertEqual(
            report.message_pattern("Failed 'a.dll' on {53F5630D-B6BF-11D0-94F2-00A0C91EFB8B} "
                                   "[0x80070002: not found]"),
            "Failed '*' on {*} [0x80070002: not found]")

    def test_a_log_is_named_without_its_archive_host_or_run_stamp(self):
        self.assertEqual(report.log_family("ORC_General/USNInfo.dev.log", "h1"), "USNInfo.dev.log")
        self.assertEqual(report.log_family("ORC_Server_h1.lab_20261210_093159.log", "h1.lab"),
                         "ORC_Server_<host>.log")

    def test_one_message_on_every_host_is_one_line(self):
        reports = [said("h1", "ORC_General/USNInfo.dev.log", self.CDROM.format(0),
                        self.CDROM.format(1)),
                   said("h2", "ORC_General/FatInfo.dev.log", self.CDROM.format(0),
                        "Cannot parse autoruns xml")]
        self.assertEqual(report.render_messages_by_text(reports, "error").splitlines(), [
            "error by message (4 message(s), 2 distinct, on 2 of 2 host(s))",
            "  2 host(s), 3x: Could not open Location '*' [0x800704b0: The device name is invalid.]",
            "      in FatInfo.dev.log, USNInfo.dev.log; on h1, h2",
            "  1 host(s), 1x: Cannot parse autoruns xml",
            "      in FatInfo.dev.log; on h2"])

    def test_many_hosts_and_logs_are_counted_not_named(self):
        reports = [said(f"h{i:02}", f"ORC_General/Tool{i}.dev.log", "same") for i in range(9)]
        lines = report.render_messages_by_text(reports, "error").splitlines()
        self.assertEqual(lines[1:], ["  9 host(s), 9x: same", "      in 9 logs"])

    def test_another_level_and_no_message_say_nothing(self):
        reports = [said("h1", "a.log", "x", view="warn")]
        self.assertEqual(report.render_messages_by_text(reports, "error"), "")


def gap_record(hosts: int, coverage: list, failed: int = 0, absent: int = 0):
    """A fleet record of 'hosts' ingested hosts h00.., plus failed and absent ones."""
    rows = [{"OrcComputerName": f"h{i:02}", "status": "ingested"} for i in range(hosts)]
    rows += [{"OrcComputerName": f"f{i}", "status": "failed"} for i in range(failed)]
    rows += [{"OrcComputerName": f"x{i}", "status": fleet.ABSENT} for i in range(absent)]
    gaps = [{"OrcComputerName": host, "table": table, "status": status}
            for host, table, status in coverage]
    return report.FleetRecord("fleet/.orca", rows, gaps)


class TestCoverageGapsByTable(unittest.TestCase):
    """The fleet block lists the gaps a line per table: what is the same everywhere is one line."""

    def render(self, record, ignore=None) -> list[str]:
        return report.render_coverage_gaps([record], ignore)

    def test_few_hosts_are_named(self):
        record = gap_record(3, [("h02", "autoruns", "no header"), ("h00", "autoruns", "no header")])
        self.assertEqual(self.render(record), ["  coverage gaps (1 table(s)):",
                                               "    autoruns: no header on 2: h00, h02"])

    def test_many_hosts_are_counted_out_of_the_ingested_ones(self):
        """Failed and absent hosts gave no dataset: a table cannot be missing from them."""
        missing = [(f"h{i:02}", "AD_computers", "missing") for i in range(12)]
        record = gap_record(20, missing, failed=2, absent=3)
        self.assertEqual(self.render(record)[1],
                         "    AD_computers: missing on 12 of 20 host(s)")

    def test_several_statuses_share_the_table_line_missing_last(self):
        record = gap_record(4, [("h00", "autoruns", "missing"), ("h01", "autoruns", "skipped"),
                                ("h02", "autoruns", "no header"), ("h03", "autoruns", "missing")])
        self.assertEqual(self.render(record)[1], "    autoruns: no header on 1: h02; "
                                                 "skipped on 1: h01; missing on 2: h00, h03")

    def test_a_table_not_fully_read_comes_before_a_missing_one(self):
        record = gap_record(3, [("h00", "AD_computers", "missing"),
                                ("h01", "volstats", "skipped"),
                                ("h02", "Users", "missing")])
        self.assertEqual([line.split(":")[0].strip() for line in self.render(record)[1:]],
                         ["volstats", "AD_computers", "Users"])

    def test_ignored_tables_are_counted_in_the_heading(self):
        record = gap_record(2, [("h00", "DNS_records", "missing"), ("h01", "DNS_records", "missing"),
                                ("h00", "AD_users", "skipped"), ("h01", "autoruns", "missing")])
        self.assertEqual(self.render(record, ["DNS_records", "AD_*"]),
                         ["  coverage gaps (1 of 3 table(s), 2 ignored):",
                          "    autoruns: missing on 1: h01"])

    def test_every_table_ignored_keeps_the_heading(self):
        """It is the only record that something was passed over."""
        record = gap_record(2, [("h00", "DNS_records", "missing")])
        self.assertEqual(self.render(record, ["DNS_records"]),
                         ["  coverage gaps (0 of 1 table(s), 1 ignored):"])

    def test_no_gap_says_nothing(self):
        self.assertEqual(self.render(gap_record(2, [])), [])

    def test_the_per_host_json_view_is_unchanged(self):
        record = gap_record(2, [("h00", "autoruns", "no header"), ("h00", "Users", "missing")])
        self.assertEqual(report.coverage_gaps([record]),
                         {"h00": ["no header autoruns", "missing Users"]})


class TestNothingFound(FleetCase):
    def test_the_message_says_what_would_have_worked(self):
        with self.assertRaisesRegex(RuntimeError,
                                    "fleet's output directory.*fleet.duckdb.*--recurse"):
            self.invoke([self.dir])


if __name__ == "__main__":
    unittest.main()
