import json
import os
import tempfile
import unittest

from orca import orcversion

COMMIT = "14e38b5bfe6ad692833d80e7bd663c23004e5131"


def outline(version, commit=None):
    body = {"version": version}
    if commit is not None:
        body["commit"] = commit
    return {"dfir-orc": {"outline": body}}


def outcome(version, commit=None):
    launcher = {"version": version}
    if commit is not None:
        launcher["commit"] = commit
    return {"dfir-orc": {"outcome": {"wolf_launcher": launcher}}}


class TestDescribeCommit(unittest.TestCase):
    def test_the_hash_of_a_describe_version(self):
        self.assertEqual(orcversion.describe_commit("v10.4.0-22-g6a7715c63-x64"), "6a7715c63")

    def test_a_build_on_a_tag_has_none(self):
        self.assertEqual(orcversion.describe_commit("v10.4.0-x64"), "")
        self.assertEqual(orcversion.describe_commit(""), "")


class TestFromDocument(unittest.TestCase):
    def test_the_commit_field_wins_over_the_describe_hash(self):
        found = orcversion.from_document(outline("v10.4.0-22-g6a7715c63-x64", COMMIT))
        self.assertEqual(found, orcversion.OrcVersion("v10.4.0-22-g6a7715c63-x64", COMMIT))

    def test_an_older_outline_still_names_its_commit(self):
        found = orcversion.from_document(outline("v10.3.4-23-gabcdef012-x86"))
        self.assertEqual(found.commit, "abcdef012")
        self.assertEqual(str(found), "v10.3.4-23-gabcdef012-x86 (commit abcdef012)")

    def test_the_outcome_names_it_too(self):
        found = orcversion.from_document(outcome("v10.4.0-x64", COMMIT))
        self.assertEqual(found, orcversion.OrcVersion("v10.4.0-x64", COMMIT))

    def test_a_document_without_a_version_names_nothing(self):
        self.assertIsNone(orcversion.from_document({"dfir-orc": {"outline": {}}}))
        self.assertIsNone(orcversion.from_document({"other": 1}))
        self.assertIsNone(orcversion.from_document([]))


class TestFromFiles(unittest.TestCase):
    def write(self, d, name, document):
        path = os.path.join(d, name)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(document, f)
        return path

    def test_the_outline_is_read_first(self):
        with tempfile.TemporaryDirectory() as d:
            paths = [self.write(d, "ORC_Outcome.json", outcome("v1.0.0-1-gaaaaaaa-x64")),
                     self.write(d, "ORC_Outline.json", outline("v1.0.0-1-gbbbbbbb-x64"))]
            self.assertEqual(orcversion.from_files(paths).commit, "bbbbbbb")

    def test_unreadable_and_missing_files_are_passed_over(self):
        with tempfile.TemporaryDirectory() as d:
            broken = os.path.join(d, "broken_Outline.json")
            with open(broken, "w", encoding="utf-8") as f:
                f.write("{")
            good = self.write(d, "ORC_Outcome.json", outcome("v2.0.0-x64"))
            found = orcversion.from_files([None, broken, os.path.join(d, "absent.json"), good])
            self.assertEqual(found, orcversion.OrcVersion("v2.0.0-x64", ""))

    def test_a_directory_with_no_document(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertIsNone(orcversion.from_directory(d))
        self.assertEqual(orcversion.describe(None), "ORC version unknown")


if __name__ == "__main__":
    unittest.main()
