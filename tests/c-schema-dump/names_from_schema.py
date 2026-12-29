#!/usr/bin/env python3
"""Write the names file schema_dump reads: "E <name>" / "T <name>" lines.

usage: names_from_schema.py <schema.json> <names.txt>
"""

import json
import sys


def main(argv):
    if len(argv) != 3:
        sys.stderr.write("usage: names_from_schema.py <schema.json> <names.txt>\n")
        return 2
    with open(argv[1], "rb") as handle:
        schema = json.loads(handle.read().decode("utf-8"))
    with open(argv[2], "w", encoding="utf-8", newline="\n") as out:
        for endpoint in schema.get("endpoints", []):
            out.write(f"E {endpoint['name']}\n")
        for ty in schema.get("types", []):
            out.write(f"T {ty['name']}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
