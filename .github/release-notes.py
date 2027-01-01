"""For release.yml: the release's text: docs/release-notes/<tag>.md, how to install it, and the files' SHA-256.

    release-notes.py <component> <file>...
"""
import hashlib
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = "https://github.com/" + os.environ.get("GITHUB_REPOSITORY", "OpenCraft-Solutions/PiNDI")
INSTALL = {
    "agent": """On a device that has PiNDI, install `{file}` under *System → Software update*, or from the Endpoint Manager. \
It is signed; settings are kept and the device reboots when done.

New devices: see the [agent README]({repo}/blob/{tag}/agent/README.md#install). The NDI SDK is not included: \
download it from [ndi.video/sdk](https://ndi.video/sdk/).""",
    "endpoint-manager": """Unzip `{file}` on the computer that runs the manager, and start it from there: see the \
[endpoint manager README]({repo}/blob/{tag}/endpoint-manager/README.md). Devices, password and settings are kept. \
The NDI SDK, needed to install PiNDI on new Pis, is not included: download it from \
[ndi.video/sdk](https://ndi.video/sdk/).""",
}


def main(component, files):
    with open(os.path.join(ROOT, component, "VERSION"), encoding="utf-8") as f:
        tag = "%s-v%s" % (component, f.read().strip())
    with open(os.path.join(ROOT, "docs", "release-notes", tag + ".md"), encoding="utf-8") as f:
        out = [f.read().strip(), "## Installing",
               INSTALL[component].format(file=os.path.basename(files[0]), repo=REPO, tag=tag)]
    for path in files:
        with open(path, "rb") as f:
            out.append("`%s` SHA-256: `%s`" % (os.path.basename(path), hashlib.sha256(f.read()).hexdigest()))
    sys.stdout.buffer.write(("\n\n".join(out) + "\n").encode())


main(sys.argv[1], sys.argv[2:])
