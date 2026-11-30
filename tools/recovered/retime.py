"""Sets the file times of a tree about to replace another, on the build host: python3 retime.py <old tree> <new tree>.

tar restores each file's own time. A file that changed but is older than an object the last build made from it
(another branch, another checkout) would then not be rebuilt. So a file identical to the one it replaces keeps that
one's time, and any other file, changed or new, gets the time of this sync. tools/recovered/vita.py runs it for every
tree it sends, and tools/vita-engine/build.sh for its sources.
"""
import filecmp
import os
import sys
import time

old, new = sys.argv[1], sys.argv[2]
now = time.time()
for d, _, files in os.walk(new):
    for n in files:
        f = os.path.join(d, n)
        o = os.path.join(old, os.path.relpath(f, new))
        if os.path.isfile(o) and filecmp.cmp(o, f, shallow=False):
            st = os.stat(o)
            os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns))
        else:
            os.utime(f, (now, now))
