"""For release.yml: can <component> be released at the version in its VERSION file?

    release-check.py <component> [--dry-run]     (a dry run may also take a version released already)

Prints version= and tag= (GitHub step outputs), or says what is missing and exits 1. Run from a checkout with tags.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "agent"))
from web.update import version_key  # noqa: E402


def fail(text):
    print("::error::" + text, file=sys.stderr)
    sys.exit(1)


def main(component, dry_run):
    with open(os.path.join(ROOT, component, "VERSION"), encoding="utf-8") as f:
        version = f.read().strip()
    if not re.fullmatch(r"\d+\.\d+\.\d+(-rc\d+)?", version):
        fail("%s/VERSION is %r, not like 2.1.0 or 2.1.0-rc1." % (component, version))
    tag = "%s-v%s" % (component, version)
    tags = subprocess.run(["git", "-C", ROOT, "tag", "--list", component + "-v*"], capture_output=True, text=True,
                          check=True).stdout.split()
    if tag in tags and not dry_run:
        fail("%s is released already: raise %s/VERSION first." % (tag, component))
    newer = [t for t in tags if version_key(t[len(component) + 2:]) > version_key(version)]
    if newer:
        fail("%s is older than %s, which is released already." % (tag, max(newer, key=lambda t: version_key(
            t[len(component) + 2:]))))
    notes = "docs/release-notes/%s.md" % tag
    if not os.path.isfile(os.path.join(ROOT, notes)):
        fail("There are no release notes: add %s." % notes)
    print("version=%s\ntag=%s" % (version, tag))


main(sys.argv[1], sys.argv[2:] == ["--dry-run"])
