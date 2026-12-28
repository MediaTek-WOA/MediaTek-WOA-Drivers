# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Resolve mixed-case WDK includes on Linux without copying or editing the kit."""
import json
import os
import sys

roots = []
for path in sys.argv[1:]:
    if not os.path.isdir(path):
        sys.exit(f"Missing WDK/SDK directory: {path}; set ROTHKO_KITS to the NuGet root")
    for directory, _, files in os.walk(os.path.abspath(path)):
        contents = [{"type": "file", "name": name,
                     "external-contents": os.path.join(directory, name)} for name in files]
        roots.append({"type": "directory", "name": directory, "contents": contents})
json.dump({"version": 0, "case-sensitive": False, "roots": roots}, sys.stdout)
