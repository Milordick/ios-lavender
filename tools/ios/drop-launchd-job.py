#!/usr/bin/env python3
"""Take jobs out of launchd's job cache: drop-launchd-job.py IN.plist OUT.plist LABEL...
com.apple.wifip2pd: without Apple's AWDL radio link it exits at once, and its clients start it again every few seconds."""
import plistlib, sys

src, out, labels = sys.argv[1], sys.argv[2], set(sys.argv[3:])
d = plistlib.load(open(src, 'rb'))
jobs = d['LaunchDaemons']
gone = [k for k, v in jobs.items() if v.get('Label') in labels]
if len(gone) != len(labels):
    sys.exit('not all of them are there: %s' % gone)
for k in gone:
    del jobs[k]
with open(out, 'wb') as f:
    plistlib.dump(d, f, fmt=plistlib.FMT_BINARY, sort_keys=False)
print('%d jobs left' % len(jobs))
