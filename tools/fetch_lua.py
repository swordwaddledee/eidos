#!/usr/bin/env python3
"""Fetch a pinned Lua 5.4.9 source archive for Eidos."""
import argparse
import hashlib
import os
import shutil
import sys
import tarfile
import urllib.request

VERSION = "5.4.9"
ARCHIVE = f"lua-{VERSION}.tar.gz"
URL = f"https://www.lua.org/ftp/{ARCHIVE}"
SHA256 = "2335b6c582a52654f94612bf10d2f4672805d05329aa6568b1d8cd9e5c6fb8e6"
FOLDER = f"lua-{VERSION}"


def default_cache():
    if os.environ.get("EIDOS_LUA_CACHE"):
        return os.environ["EIDOS_LUA_CACHE"]
    if os.name == "nt":
        return os.path.join(os.environ.get("LOCALAPPDATA", os.path.expanduser("~")), "eidos", "lua")
    if sys.platform == "darwin":
        return os.path.join(os.path.expanduser("~"), "Library", "Caches", "eidos", "lua")
    return os.path.join(os.environ.get("XDG_CACHE_HOME", os.path.expanduser("~/.cache")), "eidos", "lua")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def safe_extract(archive, destination):
    root = os.path.realpath(destination)
    with tarfile.open(archive, "r:gz") as tar:
        for member in tar.getmembers():
            target = os.path.realpath(os.path.join(destination, member.name))
            if os.path.commonpath((root, target)) != root:
                raise ValueError(f"archive member escapes destination: {member.name}")
            if member.issym() or member.islnk():
                raise ValueError(f"unexpected link in Lua source archive: {member.name}")
        tar.extractall(destination)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cache", default=default_cache())
    args = parser.parse_args()
    cache = os.path.abspath(args.cache)
    downloads = os.path.join(cache, "downloads")
    os.makedirs(downloads, exist_ok=True)
    archive = os.path.join(downloads, ARCHIVE)
    if not os.path.isfile(archive) or sha256(archive) != SHA256:
        partial = archive + ".part"
        print(f"fetch_lua: downloading {URL}")
        urllib.request.urlretrieve(URL, partial)
        got = sha256(partial)
        if got != SHA256:
            os.remove(partial)
            raise SystemExit(f"fetch_lua: SHA-256 mismatch: got {got}, expected {SHA256}")
        os.replace(partial, archive)
    destination = os.path.join(cache, FOLDER)
    if not os.path.isfile(os.path.join(destination, "src", "lua.h")):
        staging = os.path.join(cache, "~extract")
        shutil.rmtree(staging, ignore_errors=True)
        os.makedirs(staging, exist_ok=True)
        safe_extract(archive, staging)
        extracted = os.path.join(staging, FOLDER)
        if not os.path.isdir(extracted):
            raise SystemExit("fetch_lua: archive did not contain the expected source folder")
        shutil.rmtree(destination, ignore_errors=True)
        os.replace(extracted, destination)
        shutil.rmtree(staging, ignore_errors=True)
    print(destination)


if __name__ == "__main__":
    main()
