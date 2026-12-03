"""Tables orca reads although they are not whole: a headerless CSV, a row with a wrong number
of fields (10.4.1-005: every table of the XP hosts, one $I30 row of W81SP1X86U)."""
import csv
import os
import tempfile
import unittest

from orca import engine, ingest, layout

DUCKDB = engine.find_duckdb()
# Past duckdb's sniffer sample (20480 lines), as in the collected file: a bad row inside it
# fails the sniffer itself, and the file reads as not a CSV.
SAMPLE = 25000
IDENTITY = {"OrcComputerName": "w81.lab", "OrcRunId": "{R}", "OrcTimestamp": "T"}


def write(path: str, data: bytes) -> str:
    with open(path, "wb") as f:
        f.write(data)
    return path


class TestIsHeaderless(unittest.TestCase):
    def test_a_bom_alone_has_no_header(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertTrue(ingest.is_headerless(write(os.path.join(d, "a.csv"),
                                                       b"\xef\xbb\xbf")))

    def test_an_empty_or_blank_file_has_no_header(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertTrue(ingest.is_headerless(write(os.path.join(d, "a.csv"), b"")))
            self.assertTrue(ingest.is_headerless(write(os.path.join(d, "b.csv"),
                                                       b"\xff\xfe\r\x00\n\x00")))

    def test_a_header_without_rows_is_an_empty_table_not_a_headerless_one(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertFalse(ingest.is_headerless(write(os.path.join(d, "a.csv"),
                                                        b"\xef\xbb\xbfA,B\r\n")))


class TestSkipReason(unittest.TestCase):
    def test_the_reason_survives_the_collected_line_and_the_statement(self):
        line = '"W81SP1X86U",' + "x" * 400
        error = RuntimeError("duckdb failed: Invalid Input Error: CSV Error on Line: 136433\n"
                             f"Original Line: \n{line}\n"
                             "Expected Number of Columns: 13 Found: 14\n"
                             "Possible fixes:\n* Disable the parser's strict mode\n"
                             "SQL: COPY (SELECT * FROM read_csv_auto('x.csv')) TO 'y'")
        reason = ingest.skip_reason(error)
        self.assertIn("CSV Error on Line: 136433", reason)
        self.assertIn("Expected Number of Columns: 13 Found: 14", reason)
        self.assertNotIn("W81SP1X86U", reason)
        self.assertNotIn("SQL", reason)


@unittest.skipUnless(DUCKDB, "duckdb.exe not found")
class TestIncompleteTables(unittest.TestCase):
    def setUp(self):
        self.engine = engine.get_engine("duckdb")

    def test_a_headerless_csv_is_a_table_of_no_row_with_only_the_identity(self):
        with tempfile.TemporaryDirectory() as d:
            src = write(os.path.join(d, "NTFSInfo.csv"), b"\xef\xbb\xbf")
            parquet = os.path.join(d, "NTFSInfo.parquet")

            note = ingest.csv_to_parquet_any_encoding(self.engine, src, parquet, IDENTITY, None)

            self.assertEqual(note, ingest.HEADERLESS_NOTE)
            self.assertEqual(self.engine.count(parquet), 0)
            # Not 'column0': that passed for a column a newer ORC added.
            self.assertEqual(self.engine.columns(parquet), list(IDENTITY))

    def test_a_row_with_too_many_fields_is_set_aside_and_the_table_kept(self):
        with tempfile.TemporaryDirectory() as d:
            rows = b"".join(b"a%d,b%d,c%d\r\n" % (i, i, i) for i in range(SAMPLE))
            src = write(os.path.join(d, "I30Info.csv"),
                        b"A,B,C\r\n" + rows + b"bad,row,with,two,more\r\n" + rows)
            parquet = os.path.join(d, "I30Info.parquet")
            rejects = os.path.join(layout.rejected_dir(d), "I30Info.csv")

            note = ingest.csv_to_parquet_any_encoding(self.engine, src, parquet, IDENTITY, None,
                                                      rejects)

            self.assertEqual(self.engine.count(parquet), 2 * SAMPLE)
            self.assertTrue(note.startswith(ingest.REJECTED_STATUS + ": 1 kept in"), note)
            self.assertEqual(layout.note_status(note), ingest.REJECTED_STATUS)
            with open(rejects, newline="", encoding="utf-8") as f:
                kept = list(csv.DictReader(f))
            # One line, though duckdb rejects it once per field too many.
            self.assertEqual([(r["line"], r["csv_line"]) for r in kept],
                             [(str(SAMPLE + 2), "bad,row,with,two,more")])

    def test_a_row_whose_extra_fields_are_empty_is_set_aside_too(self):
        """#171: duckdb read 'help_l.cur,...,{GUID},2020-01-16 19:01:57.374,,' as a well-formed
        row - it drops empty fields past the header - and the date went in as DataSize."""
        with tempfile.TemporaryDirectory() as d:
            rows = b"".join(b"a%d,b%d,c%d\r\n" % (i, i, i) for i in range(SAMPLE))
            src = write(os.path.join(d, "I30Info.csv"),
                        b"A,B,C\r\n" + rows + b"x,y,z,,\r\n" + rows)
            parquet = os.path.join(d, "I30Info.parquet")
            rejects = os.path.join(layout.rejected_dir(d), "I30Info.csv")

            note = ingest.csv_to_parquet_any_encoding(self.engine, src, parquet, IDENTITY, None,
                                                      rejects)

            self.assertEqual(self.engine.count(parquet), 2 * SAMPLE)
            self.assertEqual(self.engine.columns(parquet), ["A", "B", "C"] + list(IDENTITY))
            self.assertTrue(note.startswith(ingest.REJECTED_STATUS + ": 1 kept in"), note)
            with open(rejects, newline="", encoding="utf-8") as f:
                kept = list(csv.DictReader(f))
            self.assertEqual([(r["line"], r["csv_line"]) for r in kept], [("", "x,y,z,,")])
            self.assertIn(f"data row {SAMPLE + 1}", kept[0]["error"])

    def test_a_header_longer_than_a_message_line_is_checked_too(self):
        """The header was read with first_line's 120-character limit: I30Info's 13 columns came
        out as 10, and the check was skipped on the very table it was written for."""
        with tempfile.TemporaryDirectory() as d:
            header = ",".join(f"ColumnNumber{i:02d}WithALongName" for i in range(13))
            row = ",".join(str(i) for i in range(13))
            src = write(os.path.join(d, "I30Info.csv"),
                        (header + "\r\n" + (row + "\r\n") * SAMPLE + row + ",,\r\n").encode())
            parquet = os.path.join(d, "I30Info.parquet")

            note = ingest.csv_to_parquet_any_encoding(
                self.engine, src, parquet, IDENTITY, None,
                os.path.join(layout.rejected_dir(d), "I30Info.csv"))

            self.assertTrue(note.startswith(ingest.REJECTED_STATUS + ": 1 kept in"), note)
            self.assertEqual(self.engine.count(parquet), SAMPLE)

    def test_a_row_whose_extra_fields_are_empty_fails_a_strict_table(self):
        with tempfile.TemporaryDirectory() as d:
            rows = b"".join(b"a%d,b%d\r\n" % (i, i) for i in range(SAMPLE))
            src = write(os.path.join(d, "t.csv"), b"A,B\r\n" + rows + b"x,y,\r\n")
            with self.assertRaises(RuntimeError) as caught:
                ingest.csv_to_parquet_any_encoding(self.engine, src,
                                                   os.path.join(d, "t.parquet"), IDENTITY, None)
            self.assertIn("extra ones empty", str(caught.exception))

    def test_a_well_formed_table_is_left_as_read(self):
        with tempfile.TemporaryDirectory() as d:
            src = write(os.path.join(d, "t.csv"), b'A,B\r\n"1,x",\r\n2,y\r\n')
            parquet = os.path.join(d, "t.parquet")
            note = ingest.csv_to_parquet_any_encoding(self.engine, src, parquet, IDENTITY, None,
                                                      os.path.join(d, "rej.csv"))
            self.assertEqual(note, "")
            self.assertEqual(self.engine.count(parquet), 2)
            self.assertFalse(os.path.exists(os.path.join(d, "rej.csv")))

    def test_without_a_rejects_path_a_ragged_file_still_fails(self):
        with tempfile.TemporaryDirectory() as d:
            rows = b"".join(b"a%d,b%d\r\n" % (i, i) for i in range(SAMPLE))
            src = write(os.path.join(d, "t.csv"), b"A,B\r\n" + rows + b"x,y,z\r\n")
            with self.assertRaises(RuntimeError):
                ingest.csv_to_parquet_any_encoding(self.engine, src,
                                                   os.path.join(d, "t.parquet"), IDENTITY, None)


class TestStrayJson(unittest.TestCase):
    def test_a_json_that_is_not_an_object_is_not_an_outcome(self):
        """The batch report's ignore.json, a list, beside a fleet crashed 'orca report'."""
        with tempfile.TemporaryDirectory() as d:
            write(os.path.join(d, "ignore.json"), b'["Azure_*"]')
            write(os.path.join(d, "odd.json"), b'{"dfir-orc": ["x"]}')
            write(os.path.join(d, "text.json"), b'"just a string"')
            self.assertEqual(ingest.find_outcome_jsons(d), [])


class TestNotesRecord(unittest.TestCase):
    def test_notes_are_written_read_back_and_removed_when_none(self):
        with tempfile.TemporaryDirectory() as d:
            ingest.write_notes([("NTFSInfo", ingest.HEADERLESS_NOTE)], d)
            self.assertEqual(layout.notes(d), {"NTFSInfo": ingest.HEADERLESS_NOTE})
            self.assertEqual(layout.note_status(ingest.HEADERLESS_NOTE), "no header")

            ingest.write_notes([], d)
            self.assertEqual(layout.notes(d), {})
            self.assertFalse(os.path.exists(layout.notes_path(d)))


if __name__ == "__main__":
    unittest.main()
