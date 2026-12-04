#!/bin/bash
# Usage: tools/clangd-setup.sh
# Writes compile_commands.json for clangd (code completion in VSCodium).
# arduino-cli's database describes the generated <sketch>.ino.cpp in build/;
# this points those entries at the real .ino files (parsed as C++ with
# Arduino.h included, as the Arduino build does). Rerun after a core update
# or when a sketch includes a new library.
set -e
cd "$(dirname "$0")/.."
FQBN=esp32:esp32:esp32c6:CDCOnBoot=cdc
SKETCHES=(RobotMain HandheldGamepad JoystickCalibration)
for sketch in "${SKETCHES[@]}"; do
  echo "Compile database: $sketch"
  arduino-cli compile --fqbn "$FQBN" --libraries libraries --only-compilation-database \
    --build-path "build/$sketch" "$sketch" > /dev/null
done
python3 - "${SKETCHES[@]}" <<'PY'
import json, os, sys
root = os.getcwd()
entries = []
for sketch in sys.argv[1:]:
    generated = os.path.join(root, "build", sketch, "sketch", sketch + ".ino.cpp")
    source = os.path.join(root, sketch, sketch + ".ino")
    for entry in json.load(open(os.path.join("build", sketch, "compile_commands.json"))):
        if entry["file"] != generated:
            continue  # Core and library files: not needed for editing.
        args = entry["arguments"]
        out = args.index("-o")
        args = args[:out] + args[out + 2:]          # No object file.
        args[args.index(generated)] = source
        args[1:1] = ["-x", "c++", "-include", "Arduino.h"]
        entries.append({"directory": root, "file": source, "arguments": args})
json.dump(entries, open("compile_commands.json", "w"), indent=1)
print(f"compile_commands.json: {len(entries)} sketches")
PY
