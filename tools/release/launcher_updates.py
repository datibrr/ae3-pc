"""Read public release metadata only. Never fetch or run an asset."""

import http.client
import json
import re


PROJECT = "https://github.com/datibrr/ae3-pc"
VERSION = "v0.2.0-beta.1"
TAG = re.compile(r"v?(\d{1,6})\.(\d{1,6})(?:\.(\d{1,6}))?(?:-(alpha|beta|rc)\.?(\d{1,6}))?")
MAX_BYTES = 2_000_000


def version(tag):
    match = TAG.fullmatch(tag) if isinstance(tag, str) else None
    if not match:
        return None
    major, minor, patch, stage, number = match.groups()
    return int(major), int(minor), int(patch or 0), ("alpha", "beta", "rc", None).index(stage), int(number or 0)


def newer_release(releases, installed=VERSION):
    if not isinstance(releases, list):
        raise ValueError("Invalid release list")
    best, result = version(installed), None
    for release in releases:
        if not isinstance(release, dict) or release.get("draft") is not False:
            continue
        tag = release.get("tag_name")
        candidate = version(tag)
        if candidate and candidate > best:
            best, result = candidate, tag
    return result


def check():
    connection = http.client.HTTPSConnection("api.github.com", timeout=5)
    try:
        connection.request("GET", "/repos/datibrr/ae3-pc/releases?per_page=30",
                           headers={"Accept": "application/vnd.github+json", "User-Agent": "AE3-PC-Launcher"})
        response = connection.getresponse()
        if response.status != 200:
            raise OSError("GitHub unavailable")
        data = response.read(MAX_BYTES + 1)
        if len(data) > MAX_BYTES:
            raise ValueError("Release list too large")
        return newer_release(json.loads(data))
    finally:
        connection.close()
