#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The name of the lift cache (.github/workflows/ios.yml): the dump's zip, and what the lifted and compiled code depends on
(the lifter, the compile step, the runtime headers the lifted C includes, the target). A cache from another key is not
used; inside one, wtbuild's own stamps still compile again whatever changed."""
import glob
import hashlib
import os
import sys

repo = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
h = hashlib.sha256()
with open(sys.argv[1], 'rb') as f:
    for b in iter(lambda: f.read(1 << 20), b''):
        h.update(b)
dump = h.hexdigest()[:12]
h = hashlib.sha256()
files = sorted(glob.glob(os.path.join(repo, 'tools', 'wtbuild', 'src', 'lifter', '*.rs')) + glob.glob(os.path.join(repo, 'runtime', '*.h'))
               + [os.path.join(repo, 'tools', 'wtbuild', 'src', n) for n in ('compile.rs', 'target.rs', 'tables.rs', 'sdklift.rs')])
for p in files:
    h.update(os.path.relpath(p, repo).encode())
    with open(p, 'rb') as f:
        h.update(f.read())
print('%s-%s' % (dump, h.hexdigest()[:12]))
