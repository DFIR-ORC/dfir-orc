"""Per-output timing records and their CSV report."""
import csv
from dataclasses import dataclass, asdict


@dataclass
class TimingRecord:
    name: str
    kind: str       # "parquet" | "csv" | "csv.trunc"
    rows: int
    bytes: int
    seconds: float
    # What is wrong with a table produced anyway (ingest.write_notes): in notes.txt, not here.
    note: str = ""


# The columns of ingest-timing.csv, as datasets already on disk have them.
TIMING_COLUMNS = ["name", "kind", "rows", "bytes", "seconds"]


def write_timing_csv(records: list[TimingRecord], path: str) -> None:
    with open(path, "w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=TIMING_COLUMNS, extrasaction="ignore")
        writer.writeheader()
        for rec in records:
            writer.writerow(asdict(rec))


def summarize(records: list[TimingRecord]) -> str:
    total = sum(r.seconds for r in records)
    slowest = sorted(records, key=lambda r: r.seconds, reverse=True)[:5]
    lines = [f"{len(records)} files in {round(total, 1)}s; slowest:"]
    for r in slowest:
        lines.append(f"  {r.name} [{r.kind}] {round(r.seconds, 2)}s")
    return "\n".join(lines)
