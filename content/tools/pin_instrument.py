#!/usr/bin/env python3
"""Write content/pins/<name>.sha256 for one instrument of a GitHub SFZ library.

    python content/tools/pin_instrument.py vsco2-clarinet \\
        sgossner/VSCO-2-CE 6dd651d55dde97fd4028699be9d4481f26917891 ClarinetSus.sfz

Downloads the .sfz and every sample it names at that commit, checks each against
the git object id GitHub records for the commit, and writes their SHA-256 in
sha256sum format (`sha256sum -c` in the instrument's DEST folder reads it). Then
add a yse_content_instrument() row to content/pack-manifest.cmake.
"""

import concurrent.futures
import hashlib
import json
import os
import posixpath
import re
import sys
import urllib.parse
import urllib.request

CONTENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def _get(url):
    with urllib.request.urlopen(url, timeout=60) as response:
        return response.read()


def _samples(sfz_path, text):
    """Library-relative paths of the samples an .sfz names, in file order."""
    default_path = ""
    found = {}
    for line in text.splitlines():
        line = line.split("//", 1)[0].rstrip()
        match = re.search(r"default_path=(.*)", line)
        if match:
            default_path = match.group(1).replace("\\", "/")
        match = re.search(r"\bsample=(.*?)(?=\s+\w+=|$)", line)
        if match and not match.group(1).startswith("*"):
            sample = default_path + match.group(1).replace("\\", "/")
            found[posixpath.normpath(posixpath.join(posixpath.dirname(sfz_path), sample))] = True
    return list(found)


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    name, repo, commit, sfz_path = sys.argv[1:]
    tree = json.loads(_get(f"https://api.github.com/repos/{repo}/git/trees/{commit}?recursive=1"))
    if tree["truncated"]:
        sys.exit("error: GitHub truncated the file list of this commit")
    blobs = {entry["path"]: entry["sha"] for entry in tree["tree"] if entry["type"] == "blob"}

    def fetch(path):
        if path not in blobs:
            sys.exit(f"error: {path} is not in {repo}@{commit}")
        data = _get(f"https://raw.githubusercontent.com/{repo}/{commit}/{urllib.parse.quote(path)}")
        if hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest() != blobs[path]:
            sys.exit(f"error: {path} is not what the commit holds")
        return data

    sfz = fetch(sfz_path)
    samples = _samples(sfz_path, sfz.decode("utf-8", errors="replace"))
    if not samples:
        sys.exit(f"error: {sfz_path} names no samples")
    size = len(sfz)
    lines = []
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for path, data in zip(samples, pool.map(fetch, samples)):
            lines.append(f"{hashlib.sha256(data).hexdigest()}  {path}\n")
            size += len(data)
    # The .sfz last: once it is there, so are its samples.
    lines.append(f"{hashlib.sha256(sfz).hexdigest()}  {sfz_path}\n")

    target = os.path.join(CONTENT, "pins", f"{name}.sha256")
    os.makedirs(os.path.dirname(target), exist_ok=True)
    with open(target, "w", encoding="utf-8", newline="\n") as out:
        out.write(f"# {repo}@{commit}\n")
        out.writelines(lines)
    print(f"{name}: {len(samples)} samples, {size / 1e6:.0f} MB -> {target}")


if __name__ == "__main__":
    main()
