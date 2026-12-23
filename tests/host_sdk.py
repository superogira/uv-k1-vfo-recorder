"""Adapt the SDK header only for a native host mock with wider pointers."""
import re
import sys
from pathlib import Path

source, out = map(Path, sys.argv[1:])
text, changes = re.subn(r'_Static_assert\(offsetof\(app_api_t,.*?\);',
                        '/* Thumb-only pointer layout check. */',
                        source.read_text(encoding='utf-8'), flags=re.S)
if changes != 2:
    raise ValueError('SDK has changed; review its ABI checks before mocking it')
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(text, encoding='utf-8')
