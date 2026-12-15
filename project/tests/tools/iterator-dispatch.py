"""Print a Type-C lazy iterator workload for typec-dev an-corpus."""

import argparse
from pathlib import Path
import re


def workload(count, distinct_fields, with_map):
    fixture = Path(__file__).resolve().parents[1] / "checker" / "permissions-iterator-analysis-perf.tc"
    source = fixture.read_text()
    header, rest = source.split("type St =", 1)
    definitions = "type St =" + rest.split("fn safeMap()", 1)[0]
    filtering = source[source.index("fn safeFilter()"):source.index("fn conflictingFilter()")]
    mapping = source[source.index("fn safeMap()"):source.index("fn conflictingMap()")]

    def specialize(text, i):
        text = re.sub(r"\b(St|Arr|safeFilter)\b", lambda m: m[0] + str(i), text)
        return re.sub(r"\bn\b", "n" + str(i), text) if distinct_fields else text

    yield header
    for i in range(count):
        yield specialize(definitions + filtering, i)
    yield "fn main() -> int = " + " + ".join(f"safeFilter{i}()" for i in range(count)) + "\n"
    if with_map:
        yield specialize(mapping, 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("count", type=int, help="number of iterator classes")
    parser.add_argument("--distinct-fields", action="store_true", help="give each element type a different field name")
    parser.add_argument("--with-map", action="store_true", help="also instantiate the lazy map adapter")
    options = parser.parse_args()
    if options.count < 1:
        parser.error("count must be positive")
    print("".join(workload(options.count, options.distinct_fields, options.with_map)), end="")
