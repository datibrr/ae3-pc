"""Build the three direct Windows runner objects from portable host sources."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "runtime"))
from build_host_archive import developer_tools, execute, resolve, sha, write_json, write_response


def sha_text(path):
    return hashlib.sha256(path.read_bytes().replace(b"\r\n", b"\n")).hexdigest()


def build(roots, out, manifest, jobs):
    compiler, _, env, sdk = developer_tools(manifest)
    patch = HERE / "research_main.patch"
    base = roots["TOOLS"] / "research_main.cpp"
    if sha_text(base) != manifest["base_runner_sha256_lf"] or sha_text(patch) != manifest["patch_sha256"]:
        raise ValueError("The runner source or overlay differs from the manifest")
    stage = out / "source"
    stage.mkdir(parents=True, exist_ok=False)
    runner_source = stage / base.name
    runner_source.write_bytes(base.read_bytes().replace(b"\r\n", b"\n"))
    patch_env = {key: value for key, value in env.items() if key not in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE")}
    patch_env["GIT_CEILING_DIRECTORIES"] = str(stage)
    subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--no-index", "--whitespace=nowarn", str(patch)],
                   cwd=stage, env=patch_env, check=True, timeout=30)

    def compile_member(row):
        name = row["member"]
        source = runner_source if name == "research_main.cpp.obj" else resolve(roots, row["source"])
        captures = {resolve(roots, path) for path in row["headers"]}
        if sha(source) != row["source_sha256"] or any(
                (sha_text if path.startswith("TOOLS:") else sha)(resolve(roots, path)) != digest
                for path, digest in row["headers"].items()):
            raise ValueError(f"Source inputs differ from the runner manifest: {name}")
        folder = out / "logs" / name
        folder.mkdir(parents=True)
        target = out / name
        response = folder / "compile.rsp"
        includes = folder / "includes.json"
        flags = ["-I" + str(resolve(roots, arg[3:-1])) if arg.startswith("-I{") else arg for arg in row["arguments"]]
        write_response(response, [*flags, f"/Fo{target}", f"/Fd{folder / 'compile.pdb'}",
                                  "/sourceDependencies", str(includes), str(source)])
        execute(compiler, [f"@{response}"], folder, folder / "compile.log", env)
        actual = json.loads(includes.read_bytes())["Data"]
        paths = {Path(path).resolve() for path in actual["Includes"]}
        non_sdk = {path for path in paths if not any(path.is_relative_to(root) for root in sdk)}
        if source.resolve() != Path(actual["Source"]).resolve() or non_sdk != captures:
            raise ValueError(f"Effective runner include set differs: {name}")
        return {"object": name, "sha256": sha(target)}

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        artifacts = list(pool.map(compile_member, manifest["members"]))
    write_json(out / "receipt.json", {"complete": True, "objects": artifacts, "game_links": 0, "guest_runs": 0})
    print(f"Built {len(artifacts)} runner objects: {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", required=True, type=Path, help="Current portable host replay root")
    parser.add_argument("--tools", required=True, type=Path, help="The repository's recomp_feasibility_codex directory")
    parser.add_argument("--deps", required=True, type=Path, help="Root of the pinned Windows dependency headers")
    parser.add_argument("--out", required=True, type=Path, help="Fresh output directory outside source inputs")
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2)
    args = parser.parse_args()
    try:
        roots = {name: path.resolve(strict=True) for name, path in
                 (("BASE", args.base), ("TOOLS", args.tools), ("DEPS", args.deps), ("LOCAL", HERE))}
        out = args.out.resolve()
        if out.exists() or any(out.is_relative_to(root) for root in roots.values()):
            raise ValueError("Use a fresh output directory outside the source inputs")
        manifest = json.loads((HERE / "manifest.json").read_bytes())
        if manifest["schema"] != 1 or len(manifest["members"]) != 3:
            raise ValueError("Unsupported three-object runner manifest")
        build(roots, out, manifest, args.jobs)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")
