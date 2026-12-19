"""Download two hours of Wikimedia pageview counts and write them as one CSV.

    python3 pageviews.py OUT_DIR [--every N]

Source: https://dumps.wikimedia.org/other/pageviews/ (not included in this repository). Each input line is
"project page views bytes". Every Nth line is kept (default 3), so that the CSV importer, which holds the whole file
in memory, fits in a few GB.
"""
import argparse
import csv
import gzip
import pathlib
import urllib.request

BASE = "https://dumps.wikimedia.org/other/pageviews/2025/2025-06/pageviews-20250602-%02d0000.gz"
HOURS = (0, 12)


def download(url, path):
    if path.exists():
        return
    request = urllib.request.Request(url, headers={"User-Agent": "colq-benchmark"})
    part = path.with_suffix(".part")
    with urllib.request.urlopen(request) as response, open(part, "wb") as out:
        while block := response.read(1 << 20):
            out.write(block)
    part.rename(path)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("out_dir", type=pathlib.Path)
    parser.add_argument("--every", type=int, default=3)
    args = parser.parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)

    rows = 0
    with open(args.out_dir / "pageviews.csv", "w", newline="", encoding="utf-8") as out:
        writer = csv.writer(out, lineterminator="\n")
        writer.writerow(["hour", "project", "page", "views"])
        for hour in HOURS:
            path = args.out_dir / ("hour%02d.gz" % hour)
            download(BASE % hour, path)
            with gzip.open(path, "rt", encoding="utf-8", errors="replace", newline="\n") as lines:
                for number, line in enumerate(lines):
                    fields = line.rstrip("\n").split(" ")
                    if number % args.every == 0 and len(fields) == 4 and fields[2].isdigit():
                        writer.writerow([hour, fields[0], fields[1], fields[2]])
                        rows += 1
    print("wrote %d rows to %s" % (rows, args.out_dir / "pageviews.csv"))


if __name__ == "__main__":
    main()
