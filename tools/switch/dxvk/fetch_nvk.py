"""Stage only the MIT Horizon NVK archive from a pinned public Mesa SDK layer."""

import hashlib
import json
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
from urllib.request import Request, urlopen


REPO = "autorunhq/switch-dev"
# Mesa 26.2.4 from danfromtico/mesa-switch at 0ff52079ca9e9e837ed27eb95a8d239f439a1864.
DIGEST = "20a1ceee3d2fa40b760764fe10542ff3a2abc70f81b2c8b4cb1dc0e9caf9e392"


def main(prefix):
    dest = prefix / "lib" / "libvulkan.a"
    dest.parent.mkdir(parents=True, exist_ok=True)
    url = f"https://ghcr.io/token?service=ghcr.io&scope=repository:{REPO}:pull"
    with urlopen(url, timeout=60) as response:
        token = json.load(response)["token"]
    req = Request(f"https://ghcr.io/v2/{REPO}/blobs/sha256:{DIGEST}")
    req.add_unredirected_header("Authorization", f"Bearer {token}")
    with tempfile.TemporaryFile() as blob:
        digest = hashlib.sha256()
        with urlopen(req, timeout=120) as response:
            while chunk := response.read(1024 * 1024):
                digest.update(chunk)
                blob.write(chunk)
        if digest.hexdigest() != DIGEST:
            sys.exit("Mesa SDK layer digest mismatch")
        blob.seek(0)
        with tarfile.open(fileobj=blob) as tar:
            archive = tar.getmember("opt/devkitpro/portlibs/switch/lib/libvulkan.a")
            if not archive.isfile():
                sys.exit("Expected a regular NVK archive")
            with tar.extractfile(archive) as src, dest.with_suffix(".tmp").open("wb") as out:
                shutil.copyfileobj(src, out)
            dest.with_suffix(".tmp").replace(dest)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
