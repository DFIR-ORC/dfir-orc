"""orca fleet: ingest every collection of a directory, one dataset per host.

A directory of results from several machines is several runs, not one. 'ingest' reads one and
refuses the rest; this reads all of them, each into its own dataset named after its own run.

Several collections at a time ('--hosts', DEFAULT_HOSTS): a host spends much of its ingest in
single-threaded work - the CMS decryption, the journal replay, 7z listing its containers - that
leaves the other cores idle, and a host with few tables never fills them. The CPUs are shared
between the hosts running ('--jobs' each), and duckdb's memory budget is split across every
worker of every host, so running hosts side by side does not multiply it. A second run costs
almost nothing - cache.ensure_dataset skips the hosts that are already current.
"""
import csv
import os
import sys
from concurrent.futures import ThreadPoolExecutor
from typing import NamedTuple

from . import cache, fleetdb, ingest, layout, orcschema, orcversion, progress, scratch
from . import sevenzip, sidecars
from .engine import get_engine

# The fleet's own bookkeeping (hosts.csv, coverage.csv): orca's '.orca' of the fleet directory
# fleetdb writes, so the fleet's output stays fleet.duckdb, fleet\ and hosts\.
FLEET_DIR = os.path.join(fleetdb.STACK_DIR, layout.ORCA_DIR)

# A host per core but one, left for 7z, the CMS decryption and the rest of the machine. With
# '--jobs' unset each host then gets one table worker (CPUs // hosts).
DEFAULT_HOSTS = max(1, (os.cpu_count() or 2) - 1)


def fleet_root(where: str) -> str:
    """The fleet's output directory, from 'where' (its FLEET_DIR)."""
    root = os.path.abspath(where)
    for _part in FLEET_DIR.split(os.sep):
        root = os.path.dirname(root)
    return root


class FleetResult(NamedTuple):
    ingested: list[tuple]        # (Collection, dataset path)
    failed: list[tuple]          # (Collection, error message)


def run_fleet(directory: str, out: str | None = None, *, password=None, private_key=None,
              cms_backend=None, engine_name="duckdb", jobs=None, refresh: bool = False,
              strict: bool = False, at_input: bool = False,
              schema: str = orcschema.AUTO_OPTION, csv: bool = False,
              csv_trunc: bool = False, exclude_cols=None, hosts: int = DEFAULT_HOSTS,
              expect: str | None = None) -> int:
    """Ingest every collection in 'directory'. Returns a process exit code.

    'expect' is a file naming the hosts the fleet should hold (read_expected): one that
    delivered nothing is recorded 'absent' in hosts.csv and the exit code says so. Without it
    a host that never answered is invisible - nothing of it is in the directory.

    A host that cannot be ingested costs that host and nothing else: on a hundred machines the
    one truncated archive must not take the other ninety-nine with it, which is what '--strict'
    would do and what the default - skipping a single table - does not cover.
    """
    # Before any host, not after: a mistyped --schema or --expect should not cost the length
    # of an ingest.
    typing = orcschema.resolve(schema)
    expected = read_expected(expect) if expect else []

    collections, result, keep_dir = ingest_collections(
        directory, out, password=password, private_key=private_key, cms_backend=cms_backend,
        engine_name=engine_name, jobs=jobs, refresh=refresh, strict=strict, at_input=at_input,
        csv=csv, csv_trunc=csv_trunc, exclude_cols=exclude_cols, group=layout.HOSTS_DIR,
        hosts=hosts, elsewhere=True)
    if not collections:
        # Name where they are: a platform that delivers into '<run>\output' leaves nothing at
        # the top of '<run>', and the bare message reads as a collection orca cannot open.
        inside = collection_dirs_under(directory)
        where = ("; there is one in " + ", ".join(f"'{path}'" for path in inside[:3])
                 + (f" and {len(inside) - 3} more" if len(inside) > 3 else "")
                 + ": give that directory") if inside else ""
        raise RuntimeError(f"no collection found in '{directory}': no Orc Outcome json "
                           f"and no archive{where}")

    absent = absent_hosts(expected, collections)
    # Under keep_dir, the same place the decrypted archives went: the current directory, --out,
    # the collection directory, or the scratch fallback - so a directory orca could not write
    # to does not fail here, after every host was ingested.
    write_coverage(os.path.join(keep_dir, FLEET_DIR), collections, result, absent)

    print(f"{len(result.ingested)} of {len(collections)} collection(s) ingested")
    if result.failed:
        names = ", ".join(c.computer_name or "unnamed" for c, _ in result.failed)
        print(f"{len(result.failed)} failed: {names}")
    if expect:
        print(f"{len(expected) - len(absent)} of {len(expected)} expected host(s) delivered"
              + (f"; absent: {', '.join(absent)}" if absent else ""))
        unexpected = unexpected_collections(expected, collections)
        if unexpected:
            print(f"{len(unexpected)} collection(s) not in '{expect}': {', '.join(unexpected)}")

    if not write_database(keep_dir, collections, result, engine_name, typing, refresh, absent):
        return 1

    return 1 if result.failed or absent else 0


def collection_dirs_under(directory: str) -> list[str]:
    """The directories below 'directory' that hold a collection: an Outcome, sealed or plain,
    or a result archive.

    Datasets are not looked into - each keeps a copy of its Outcome and of its archives - nor
    is orca's own bookkeeping.
    """
    found = []
    for root, children, _files in os.walk(directory):
        children[:] = sorted(name for name in children if name != layout.ORCA_DIR
                             and not cache.is_dataset(os.path.join(root, name)))
        for name in children:
            path = os.path.join(root, name)
            if (ingest.loose_archives(path) or ingest.sealed_sidecars(path)
                    or any(sidecars.kind_of(sidecar)[0] == "outcome"
                           for sidecar in sidecars.plain_sidecars(path))):
                found.append(path)
    return found


def read_expected(path: str) -> list[str]:
    """The host names of an --expect file: one per line; blank lines and '#' comments skipped.

    Only names, whatever else a site's machine list carries: a wrapper turns such a list into
    this (tools/ci in the superproject does it for the test platform's machinelist.txt, which
    also holds credentials that must not reach the fleet's records).
    """
    try:
        with open(path, encoding="utf-8-sig") as f:
            lines = f.read().splitlines()
    except OSError as error:
        raise RuntimeError(f"cannot read the expected hosts '{path}': {error}") from error

    names = []
    for line in lines:
        name = line.strip()
        if name and not name.startswith("#") and name not in names:
            names.append(name)
    if not names:
        raise RuntimeError(f"'{path}' names no host: one host name per line")
    return names


def host_keys(name: str) -> set[str]:
    """What a host name matches on: itself and its first label, without case.

    A list says 'DOM-DC-W2008' where the Outcome says 'DOM-DC-W2008.dom2008.lab', or the
    reverse: either side may be the fully qualified one.
    """
    name = (name or "").strip().lower()
    return {name, name.split(".")[0]} if name else set()


def absent_hosts(expected: list[str], collections: list) -> list[str]:
    """The expected hosts no collection of the directory is from, a failed one included (it
    did deliver)."""
    seen = set()
    for collection in collections:
        seen |= host_keys(collection.computer_name)
    return [name for name in expected if not host_keys(name) & seen]


def unexpected_collections(expected: list[str], collections: list) -> list[str]:
    """The collections from a host the list does not name: a typo in the list, or a machine
    nobody planned for - said, never dropped."""
    wanted = set()
    for name in expected:
        wanted |= host_keys(name)
    return [c.computer_name or "unnamed collection" for c in collections
            if not host_keys(c.computer_name) & wanted]


def ingest_collections(directory: str, out: str | None = None, *, password=None,
                       private_key=None, cms_backend=None, engine_name="duckdb", jobs=None,
                       refresh: bool = False, strict: bool = False, at_input: bool = False,
                       csv: bool = False, csv_trunc: bool = False, exclude_cols=None,
                       elsewhere: bool = False, group: str | None = None,
                       hosts: int = DEFAULT_HOSTS) -> tuple[list, FleetResult, str]:
    """A dataset for every collection in 'directory', ingested or reused: (collections, result,
    keep_dir). No collection is an empty list, not an error: the caller says what that means.

    The loop 'fleet' and 'report' share. 'elsewhere' and 'group' are cache.ensure_dataset's:
    a current dataset in another default place is used rather than ingested again, and a fleet
    puts its datasets under 'hosts'.
    """
    seven = sevenzip.find_7z()
    if not seven:
        raise RuntimeError("7z.exe not found")

    # The scratch base first: every host's ingest moves it to 'out' (scratch.use), and moving it
    # clears it - the Outcomes and Outlines sidecars.resolve unseals there just below included,
    # which lost every host of an encrypted fleet given --out. Taken once here, before the
    # threads, it is a no-op for each host, and no two hosts clear it at once.
    scratch.use(out)
    scratch.root()

    # Plain sidecars before grouping, never after: an encrypted fleet's Outcomes are sealed,
    # and grouping first finds no Outcome, one unnamed collection, and ingests every host into
    # one dataset. keep_dir is the output - the current directory, --out, the collection with
    # --out-at-input - whose datasets already hold the plain copies of a fleet ingested before.
    keep_dir, _ = layout.resolve(directory, out, at_input=at_input)
    resolved = sidecars.resolve(directory, keep_dir, seven, private_key, cms_backend, refresh)
    collections, unattached = sidecars.group(directory, resolved)
    for path in unattached:
        print(f"'{os.path.basename(path)}' belongs to no run: no Outcome or Outline names it")

    # '--jobs' is the fleet's: the table workers every host shares (progress.Slots), so a lone
    # host gets all of them and the last big host takes the ones the small hosts gave back.
    # '--hosts' only bounds how many are in flight - decrypting, listing, converting - at once.
    parallel = max(1, min(hosts or 1, len(collections)))
    workers = jobs or os.cpu_count() or 4
    slots = progress.Slots(workers) if parallel > 1 else None
    options = dict(collection=None, jobs=workers, password=password, private_key=private_key,
                   cms_backend=cms_backend, engine_name=engine_name, refresh=refresh,
                   strict=strict, at_input=at_input, csv=csv, csv_trunc=csv_trunc,
                   exclude_cols=exclude_cols, elsewhere=elsewhere, group=group,
                   slots=slots)
    if parallel > 1:
        print(f"{len(collections)} collection(s): {parallel} host(s) at a time, "
              f"{workers} table worker(s) shared between them")
        outcomes = ingest_parallel(directory, out, collections, options, parallel)
    else:
        outcomes = [ingest_host(directory, out, collection, options, index, len(collections))
                    for index, collection in enumerate(collections)]

    # In the order of 'collections', whatever order the hosts finished in.
    result = FleetResult([], [])
    for collection, dataset, error in outcomes:
        if error is None:
            result.ingested.append((collection, dataset))
        else:
            result.failed.append((collection, error))
    return collections, result, keep_dir


def ingest_host(directory: str, out: str | None, collection, options: dict, index: int,
                total: int) -> tuple:
    """(collection, dataset, None) or (collection, None, error) for one host of a fleet."""
    who = collection.computer_name or "unnamed collection"
    print(ingest.archive_counter("", "host", index, total, who) + ", "
          + orcversion.describe(orcversion.from_collection(collection)))
    try:
        dataset = cache.ensure_dataset(directory, out, **{**options, "collection": collection})
        return collection, dataset, None
    except (RuntimeError, OSError) as error:
        print(f"'{who}' failed: {error}")
        return collection, None, str(error)


def ingest_parallel(directory: str, out: str | None, collections: list, options: dict,
                    parallel: int) -> list[tuple]:
    """ingest_host for every collection, 'parallel' at a time.

    Each host's own lines are held and printed in one block when it finishes (ThreadRoutedOutput);
    what is printed live is the progress: the hosts done, and every host's table counter.
    The table workers, and the memory budget split by them, are shared ('slots').
    """
    hosts = progress.Progress("hosts", len(collections))
    router = progress.ThreadRoutedOutput(sys.stdout)

    def one(index: int, collection) -> tuple:
        hosts.started()
        print(f"  started host {index + 1}/{len(collections)}: "
              f"{collection.computer_name or 'unnamed collection'}")
        router.begin()
        try:
            found = ingest_host(directory, out, collection, options, index, len(collections))
        finally:
            held = router.end()
            router.emit(held)
        hosts.finished(collection.computer_name or "unnamed collection")
        return found

    saved = sys.stdout
    sys.stdout = router
    try:
        with ThreadPoolExecutor(max_workers=parallel) as pool:
            futures = [pool.submit(one, index, collection)
                       for index, collection in enumerate(collections)]
            return [future.result() for future in futures]
    finally:
        sys.stdout = saved


HOST_COLUMNS = ["OrcComputerName", "OrcRunId", "dataset", "status", "error"]

# hosts.csv status of an expected host that delivered nothing (--expect).
ABSENT = "absent"
COVERAGE_COLUMNS = ["OrcComputerName", "table", "status"]


def host_rows(collections: list, result: FleetResult, root: str | None = None,
              absent=()) -> list[list[str]]:
    """One row per collection, failed ones included, then one per expected host that delivered
    nothing ('absent'): the denominator of any fleet answer.

    With 'root', the fleet's directory, each dataset is written relative to it (stored_dataset).
    """
    # By identity, not equality: 'result' is built from the very objects in 'collections'.
    datasets = {id(collection): dataset for collection, dataset in result.ingested}
    failures = {id(collection): message for collection, message in result.failed}

    rows = []
    for collection in collections:
        if id(collection) in failures:
            rows.append([collection.computer_name, collection.run_id, "", "failed",
                         failures[id(collection)]])
        else:
            rows.append([collection.computer_name, collection.run_id,
                         stored_dataset(datasets[id(collection)], root), "ingested", ""])
    for name in absent:
        rows.append([name, "", "", ABSENT, "expected, no collection found"])
    return rows


def stored_dataset(dataset: str, root: str | None) -> str:
    """'dataset' as the fleet's records hold it: relative to 'root', the fleet's directory.

    Relative so that a fleet copied off the analysis machine, or moved to another disk, still
    names its own datasets. Absolute where no relative path exists (another drive), and that
    record breaks on a move the way every record did before.
    """
    if not root:
        return dataset
    try:
        return os.path.relpath(dataset, root)
    except ValueError:
        return os.path.abspath(dataset)


def dataset_of(row: dict, where: str) -> str:
    """The dataset a hosts.csv row names, as a path: relative ones are under the fleet's directory
    (fleet_root of 'where', the FLEET_DIR). An absolute one - a dataset on another drive, see
    stored_dataset - is kept. Empty for a host that failed."""
    dataset = row.get("dataset") or ""
    if not dataset:
        return ""
    return os.path.normpath(os.path.join(fleet_root(where), dataset))


def coverage_rows(result: FleetResult) -> list[list[str]]:
    """The gaps: a table a host could not read, and a table family other hosts produced and this
    one did not.

    Families, not table names: a per-volume table is named after its volume, and by name every
    host would be 'missing' every other host's volumes. Only the gaps are listed - absent means
    present - so a healthy fleet gives a short list in which every line is something to look
    at. Keyed by dataset, not computer name: the same host collected twice is two runs with two
    sets of gaps.
    """
    produced = {dataset: set(fleetdb.dataset_families(dataset))
                for _, dataset in result.ingested}
    everywhere = set().union(*produced.values()) if produced else set()

    rows = []
    for collection, dataset in result.ingested:
        # First: a table with no header or with rows set aside is present, so not 'missing',
        # yet no more complete than a skipped one - and the fleet block lists the first gaps.
        for name, note in sorted(layout.notes(dataset).items()):
            rows.append([collection.computer_name, name, layout.note_status(note)])

        skipped = sorted(layout.skipped(dataset))
        for name in skipped:
            rows.append([collection.computer_name, name, "skipped"])

        # A skipped table was collected, so it is not missing as well: one line, the true one.
        entries = dict(layout.table_entries(dataset))
        unread = {fleetdb.family_of(name, entries.get(name, "")) for name in skipped}
        for family in sorted(everywhere - produced[dataset] - unread):
            rows.append([collection.computer_name, family, "missing"])
    return rows


HOSTS_FILE = "hosts.csv"
COVERAGE_FILE = "coverage.csv"


def _read_csv(path: str) -> list[dict]:
    """The rows of one of the fleet's own CSVs; empty when it is not there."""
    try:
        with open(path, newline="", encoding="utf-8") as f:
            return list(csv.DictReader(f))
    except OSError:
        return []


def read_hosts(where: str) -> list[dict]:
    """hosts.csv as write_coverage wrote it under 'where' (the FLEET_DIR)."""
    return _read_csv(os.path.join(where, HOSTS_FILE))


def read_coverage(where: str) -> list[dict]:
    """coverage.csv as write_coverage wrote it under 'where'."""
    return _read_csv(os.path.join(where, COVERAGE_FILE))


def _write_csv(path: str, columns: list[str], rows: list[list[str]]) -> None:
    with open(path, "w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(columns)
        writer.writerows(rows)


def write_coverage(where: str, collections: list, result: FleetResult, absent=()) -> None:
    """Record which hosts answered, and which tables they could not produce, under 'where'.

    A stacking query over a glob reads the hosts that have the file and says nothing about the
    rest: if fourteen hosts produced no autoruns because the command failed, the answer
    describes eighty-six while reading as if it described a hundred. In hunting, 'absent'
    reading as 'clean' is the dangerous failure, so the denominator is written down.
    """
    os.makedirs(where, exist_ok=True)
    _write_csv(os.path.join(where, HOSTS_FILE), HOST_COLUMNS,
               host_rows(collections, result, fleet_root(where), absent))
    _write_csv(os.path.join(where, COVERAGE_FILE), COVERAGE_COLUMNS, coverage_rows(result))


def write_database(where: str, collections: list, result: FleetResult,
                   engine_name: str = "duckdb", typing=None, refresh: bool = False,
                   absent=()) -> bool:
    """Write the fleet database beside the datasets (see fleetdb). False when it could not be.

    The datasets do not depend on it, so a database that cannot be written is reported rather
    than raised, after every host was ingested; the exit code still says so.
    """
    if not result.ingested:
        return True

    database = fleetdb.database_path(where)
    families = fleetdb.fleet_families([dataset for _, dataset in result.ingested])
    tables = {"orca_hosts": (HOST_COLUMNS, host_rows(collections, result, where, absent)),
              "orca_coverage": (COVERAGE_COLUMNS, coverage_rows(result))}
    try:
        built = fleetdb.build_database(get_engine(engine_name), database, families, tables,
                                       typing, refresh)
    except RuntimeError as error:
        print(f"could not write the fleet database '{database}': {error}")
        return False

    views = len(families) - sum(1 for view, _ in built.skipped if view in families)
    state = "current, not rebuilt (--refresh to force)" if built.reused else "written"
    print(f"fleet database {state}: {database} ({views} view(s), {built.typed} typed, over "
          f"{fleetdb.STACK_DIR}{os.sep}; open from its directory: duckdb {fleetdb.DATABASE_NAME}, "
          f"or elsewhere after SET file_search_path='{os.path.dirname(os.path.abspath(database))}')")
    print(f"  typed views: {typing.source}" if typing else
          "  no ORC schema found: no typed views (pass --schema)")
    for view, reason in built.skipped:
        print(f"  view skipped: {view}: {reason}")
    report_outdated(built.outdated, typing)
    return True


def report_outdated(outdated: list, typing) -> None:
    """Name the tables carrying columns their schema does not know, and what to do about it.

    With the bundled schema that means the fleet was collected by a newer ORC than this orca
    knows, and that ORC's binary describes them. Read from their values in the meantime when
    the typing infers, left text when it does not.
    """
    if not outdated:
        return

    fate = "typed from their values" if typing is not None and typing.infer else "they stay text"
    print(f"  {len(outdated)} table(s) have columns the schema does not know; {fate}:")
    for family, columns in outdated:
        print(f"    {family}: {', '.join(columns)}")
    schemas = typing.schemas if typing is not None else None
    if schemas is not None and schemas.source == orcschema.BUNDLED_SOURCE:
        print("  the collection was likely made by a newer ORC than the bundled schema; for its "
              "own types, pass --schema with the path of the DFIR-ORC.exe that collected it")
