"""Record a command and its exact output for this frontend experiment."""

import datetime
import json
import subprocess
import sys
from pathlib import Path

LOGS = Path(__file__).resolve().parents[1] / "build/logs"
LOGS.mkdir(parents=True, exist_ok=True)
name, *command = sys.argv[1:]
log = LOGS / f"{name}.log"
attempt = 1
while log.exists():
    attempt += 1
    log = LOGS / f"{name}-{attempt}.log"
started = datetime.datetime.now(datetime.timezone.utc).isoformat()
with log.open("w") as stream:
    result = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT)
record = {
    "started": started,
    "cwd": str(Path.cwd()),
    "command": command,
    "exit_status": result.returncode,
    "log": str(log),
}
with (LOGS / "commands.jsonl").open("a") as stream:
    stream.write(json.dumps(record) + "\n")
print(json.dumps(record))  # noqa: T201 -- command-line evidence report
if result.returncode:
    print(log.read_text()[-6000:])  # noqa: T201 -- command failure diagnostic
sys.exit(result.returncode)
