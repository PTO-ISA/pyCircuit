"""Check a log against values written in the test.

  structured_cpp_events.py LOG --cycles N [--instances a,b] [--kinds a,b]
                         [--every SPEC | --empty] [--at K:RECORDS ...]

The log must hold the same number of records in every cycle, then one result
record. Record k of a cycle has evaluation_epoch k and commit_epoch k + 1.
The result is TERMINATED, has no error and reports epoch_time N.

A SPEC lists the values of one record, in order, as kind=value with kind=value;
bool is true or false and integer is a decimal string, so an empty SPEC means
that the event carries no value. RECORDS is one SPEC per record of the cycle,
in log order, separated by ';'. A cycle whose RECORDS holds one SPEC only
must hold that SPEC in every record.

  --at K:RECORDS
           cycle K holds exactly these records; may be repeated
  --every  every cycle that is not listed holds these records
  --empty  every cycle that is not listed carries no value
  --kinds  no record holds a value of any other kind
  --instances a,b
           the instance path of each record of a cycle, in log order, and no
           other. Two instances of one definition are thereby checked to be
           distinct paths that both report.

A value is compared with its JSON type: a bool is true or false and an
integer a decimal string, so the number 1 never passes for true, nor a
number for an integer.

The expected values come from reading the GFIR input, never from an
implementation. Exit code 0 when the log satisfies all of it.
"""

import argparse
import json


def spec(text):
    values = []
    for item in text.split(",") if text else []:
        kind, value = item.split("=")
        if kind == "bool":
            if value not in ("true", "false"):
                raise SystemExit(f"bad bool value: {item}")
            values.append([kind, "bool", value == "true"])
        elif kind == "integer":
            if not value.isdigit():
                raise SystemExit(f"bad integer value: {item}")
            values.append([kind, "str", value])
        else:
            raise SystemExit(f"bad value kind: {item}")
    return values


def records(text):
    return [spec(part) for part in text.split(";")]


parser = argparse.ArgumentParser()
parser.add_argument("log")
parser.add_argument("--cycles", type=int, required=True)
parser.add_argument("--instances", default="")
parser.add_argument("--kinds", default="")
parser.add_argument("--every", default=None)
parser.add_argument("--empty", action="store_true")
parser.add_argument("--at", action="append", default=[])
arguments = parser.parse_args()
cycles = arguments.cycles
instances = [item for item in arguments.instances.split(",") if item]
kinds = set(arguments.kinds.split(",")) - {""}

expected = {}
for item in arguments.at:
    cycle, text = item.split(":", 1)
    expected[int(cycle)] = records(text)
default = None
if arguments.empty:
    default = [[]]
elif arguments.every is not None:
    default = records(arguments.every)
if default is not None:
    for cycle in range(cycles):
        expected.setdefault(cycle, default)
# The records of one cycle. --instances states them; otherwise the longest
# RECORDS does, and every cycle must state that many or one.
count = len(instances) or max(map(len, expected.values()), default=1)
for cycle, want in expected.items():
    if len(want) not in (1, count):
        raise SystemExit(f"cycle {cycle} lists {len(want)} records, expected {count}")

rows = [
    json.loads(line) for line in open(arguments.log, encoding="utf-8") if line.strip()
]
logs, result = rows[:-1], rows[-1]
problems = []
if result.get("kind") != "result":
    problems.append("the last record is not a result record")
if result.get("status") != "TERMINATED":
    problems.append(f"status is {result.get('status')!r}")
if result.get("error") is not None:
    problems.append(f"error is {result.get('error')!r}")
if str(result.get("epoch_time")) != str(cycles):
    problems.append(f"epoch_time is {result.get('epoch_time')!r}")
if len(logs) != cycles * count:
    problems.append(f"{len(logs)} log records, expected {cycles} cycles of {count}")
for index, row in enumerate(logs):
    cycle, ordinal = divmod(index, count)
    where = f"record {ordinal} of cycle {cycle}"
    if row.get("kind") != "log":
        problems.append(f"{where} is a {row.get('kind')!r} record")
        continue
    if instances:
        path = row.get("instance")
        if path != instances[ordinal]:
            problems.append(
                f"{where} belongs to instance {path!r}, "
                f"expected {instances[ordinal]!r}"
            )
        where += f" (instance {path!r})"
    if (str(row.get("evaluation_epoch")), str(row.get("commit_epoch"))) != (
        str(cycle),
        str(cycle + 1),
    ):
        problems.append(
            f"{where} has evaluation_epoch {row.get('evaluation_epoch')!r} "
            f"and commit_epoch {row.get('commit_epoch')!r}"
        )
    # The JSON type travels with the value: Python says True == 1.
    values = [
        [value.get("kind"), type(value.get("value")).__name__, value.get("value")]
        for value in row.get("values", [])
    ]
    if kinds and any(kind not in kinds for kind, _, _ in values):
        problems.append(f"{where} has a value of another kind: {values}")
    if (
        cycle in expected
        and values != expected[cycle][min(ordinal, len(expected[cycle]) - 1)]
    ):
        problems.append(f"{where} holds {values}, expected {expected[cycle]}")
for problem in problems[:20]:
    print("MISMATCH " + problem)
print(
    f"{min(len(logs), cycles * count)} of {cycles * count} records checked, "
    f"{len(problems)} problems"
)
raise SystemExit(1 if problems else 0)
