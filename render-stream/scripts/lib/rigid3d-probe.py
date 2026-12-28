#!/usr/bin/env python3
"""The runner's records about the host's resources in the material scene.

probe asks the host itself for each hash, on a new connection each, and records
the status. reduce copies from the host's private resource log the rows of the
served set and every row that names the texture, with named fields only. Neither
writes or prints a header, a token or a body.
"""
import argparse
import http.client
import json
from pathlib import Path
import sys

# The log's operations on the served set, copied whatever they name.
SERVING = ("pin", "retire", "http-get")


def probe(args):
    credential = args.credential_file.read_text().strip()
    with args.out.open("x") as log:
        for ordinal, digest in enumerate(args.hashes, 1):
            connection = http.client.HTTPConnection("127.0.0.1", args.port, timeout=10)
            try:
                connection.request("GET", f"/resources/sha256/{digest}",
                                   headers={"Authorization": f"Bearer {credential}"})
                response = connection.getresponse()
                response.read()
            finally:
                connection.close()
            print(json.dumps(dict(ordinal=ordinal, event="probe", hash=digest,
                                  status=response.status)), file=log, flush=True)


def reduce(args):
    rows = []
    for line in args.log.read_bytes().splitlines(keepends=True):
        if not line.endswith(b"\n"):
            raise ValueError("incomplete row")
        row = json.loads(line)
        if row["op"] not in SERVING and row.get("hash") != args.texture:
            continue
        # "status" in the log is a call's outcome; the HTTP status is "http_status".
        rows.append(dict(ordinal=len(rows) + 1, event="resource", op=row["op"],
                         hash=row.get("hash") or "", frame=row["frame"],
                         status=row.get("http_status")))
    with args.out.open("x") as log:
        log.writelines(json.dumps(row) + "\n" for row in rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    command = commands.add_parser("probe")
    command.add_argument("--port", type=int, required=True)
    command.add_argument("--credential-file", type=Path, required=True)
    command.add_argument("--out", type=Path, required=True)
    command.add_argument("hashes", nargs="+")
    command.set_defaults(run=probe)
    command = commands.add_parser("reduce")
    command.add_argument("log", type=Path)
    command.add_argument("out", type=Path)
    command.add_argument("--texture", required=True)
    command.set_defaults(run=reduce)
    args = parser.parse_args()
    try:
        args.run(args)
    except Exception as error:
        # A message or a traceback can quote the request's headers or a log row.
        parser.exit(1, f"rigid3d-probe: {type(error).__name__}\n")


if __name__ == "__main__":
    main()
