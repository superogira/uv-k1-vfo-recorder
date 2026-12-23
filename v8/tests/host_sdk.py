"""Adapt only pointer-dependent v8 SDK assertions for native tests."""
import re
import sys
from pathlib import Path

source, output = map(Path, sys.argv[1:])
text = source.read_text()
for pattern, expected in [
    (r'_Static_assert\(offsetof\(app_api_t,.*?\);', 2),
    (r'_Static_assert\(sizeof\(app_probe_rec_t\).*?\);', 1),
]:
    text, count = re.subn(pattern, '/* Target-pointer assertion checked by ARM compilation. */', text, flags=re.S)
    assert count == expected, 'Review changed upstream ABI before generating host header'
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text(text)
