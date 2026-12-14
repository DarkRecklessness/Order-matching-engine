import json
import re
import subprocess
import sys
import urllib.request
from datetime import datetime, timezone
from pathlib import Path


OSV_QUERY_URL = "https://api.osv.dev/v1/query"


def run(*command):
    return subprocess.check_output(command, text=True).strip()


def in_container(image, *command):
    return run("docker", "run", "--rm", "--network", "none", "--entrypoint",
               command[0], image, *command[1:])


def osv_advisories(commit):
    query = {"commit": commit}
    advisories = []
    while True:
        request = urllib.request.Request(OSV_QUERY_URL, json.dumps(query).encode(),
                                         headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=30) as response:
            result = json.load(response)
        advisories.extend(result.get("vulns", []))
        token = result.get("next_page_token")
        if not token:
            return advisories
        query["page_token"] = token


def main():
    build_image, runtime_image, report = sys.argv[1:]
    revision = run("git", "rev-parse", "HEAD")
    ids = {}
    for role, image in (("build", build_image), ("runtime", runtime_image)):
        image_revision = run("docker", "image", "inspect", "--format",
                             '{{index .Config.Labels "org.opencontainers.image.revision"}}', image)
        if image_revision != revision:
            raise SystemExit(f"{role} image has revision {image_revision}, expected {revision}")
        ids[role] = run("docker", "image", "inspect", "--format", "{{.Id}}", image)

    dependencies = []
    for name, usage in (("asio", "compiled headers"), ("googletest", "tests only")):
        commit = in_container(ids["build"], "git", "-C", f"/build/_deps/{name}-src",
                              "rev-parse", "HEAD")
        if not re.fullmatch(r"[a-f0-9]{40}", commit):
            raise SystemExit(f"Cannot identify resolved revision of {name}")
        dependencies.append({"name": name, "usage": usage, "commit": commit,
                             "advisories": osv_advisories(commit)})

    package_info = in_container(ids["runtime"], "dpkg-query", "-W", "libssl3t64", "libstdc++6")
    data = {"revision": revision, "image_ids": ids,
            "timestamp_utc": datetime.now(timezone.utc).isoformat(),
            "advisory_source": OSV_QUERY_URL, "source_dependencies": dependencies,
            "runtime_linked_packages": package_info.splitlines()}
    output = Path(report)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
