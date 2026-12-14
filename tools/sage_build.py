#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""M34 reproducible host content builds. Standard library, Python >= 3.10.

Recipes never contain commands. Native importers remain in libsage_pack. A cache
entry is an immutable one-asset SAGEPAK2 plus a checked recipe and SHA-256 digest.
"""
import argparse
import concurrent.futures
import hashlib
import heapq
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from urllib.parse import unquote, urlsplit

VERSION = 1
TYPES = {"blob": 0, "shader": 1, "texture": 2, "mesh": 3, "schema": 8, "material": 11, "script": 15, "scene": 5}
CANCEL = threading.Event()
INCLUDE = re.compile(r'^\s*#\s*include\s+(.+?)\s*$', re.M)
MESH_SETTINGS = {"coordinates": "gltf-rh-y-up-mesh-local", "skeleton": "reject",
                 "materials": "preserve-indices", "color": "linear-factors"}


class BuildError(Exception):
    pass


class Cancelled(BuildError):
    pass


def canonical(obj):
    return (json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False) + "\n").encode()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def read_json(path):
    def unique(pairs):
        out = {}
        for key, value in pairs:
            if key in out:
                raise BuildError(f"duplicate JSON key: {key}")
            out[key] = value
        return out
    return json.loads(Path(path).read_text(encoding="utf-8"), object_pairs_hook=unique,
                      parse_constant=lambda s: (_ for _ in ()).throw(BuildError(f"nonfinite JSON number: {s}")))


def check_keys(obj, allowed, label):
    if not isinstance(obj, dict) or set(obj) - set(allowed):
        raise BuildError(f"{label}: expected object with fields {sorted(allowed)}")


def relative(value):
    if not isinstance(value, str) or not value or any(ord(c) < 32 for c in value) or "\\" in value or ":" in value:
        raise BuildError(f"invalid project path: {value!r}")
    p = PurePosixPath(value)
    if p.is_absolute() or str(p) != value or ".." in p.parts or value.startswith("-"):
        raise BuildError(f"expected normalized relative path: {value!r}")
    return value


def source_path(root, name):
    p = (root / relative(name)).resolve()
    if not p.is_relative_to(root) or not p.is_file():
        raise BuildError(f"missing or outside-project input: {name}")
    return p


def check_cancel():
    if CANCEL.is_set():
        raise Cancelled("build cancelled; completed cache entries are reusable")


def atomic_write(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temp = tempfile.mkstemp(prefix=".sage-write-", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temp, path)
    finally:
        Path(temp).unlink(missing_ok=True)


def sync_directory(path):
    if os.name == "posix":
        fd = os.open(path, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def run(argv, cwd, timeout):
    check_cancel()
    # No shell, including shader compilation. Logs go to a file, not an unbounded pipe.
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen([str(a) for a in argv], cwd=cwd, stdout=log, stderr=log,
                                start_new_session=(os.name == "posix"))
        start = time.monotonic()
        try:
            while proc.poll() is None:
                check_cancel()
                if time.monotonic() - start > timeout:
                    raise BuildError(f"worker timeout after {timeout:g}s: {Path(argv[0]).name}")
                CANCEL.wait(.02)
        finally:
            if proc.poll() is None:
                if os.name == "posix":
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                else:
                    proc.kill()
                proc.wait()
        if proc.returncode:
            log.seek(0, 2)
            log.seek(max(0, log.tell() - 8192))
            raise BuildError(f"{Path(argv[0]).name} exited {proc.returncode}:\n" + log.read().decode(errors="replace"))


def pin(packer, glslc, name):
    if not name.strip():
        raise BuildError("toolchain name must be nonempty")
    return {"version": VERSION, "name": name, "driver_sha256": digest(__file__),
            "scene_compiler_sha256": digest(Path(__file__).with_name("sage_scene.py")),
            "packer_sha256": digest(packer), "glslc_sha256": digest(glslc) if glslc else None,
            "byte_order": sys.byteorder}


def verify_tools(lock, packer, glslc, shader):
    check_keys(lock, {"version", "name", "driver_sha256", "packer_sha256", "glslc_sha256", "byte_order", "scene_compiler_sha256"}, "toolchain lock")
    actual = pin(packer, glslc, lock.get("name", ""))
    if lock.get("version") != VERSION or lock != actual:
        raise BuildError("pinned toolchain differs; distribute the pinned binaries/driver or explicitly repin")
    if shader and not glslc:
        raise BuildError("shader recipes require pinned --glslc")


def gltf_document(path):
    raw = path.read_bytes()
    if path.suffix.lower() == ".glb":
        if len(raw) < 20 or raw[:4] != b"glTF" or struct.unpack_from("<II", raw, 4) != (2, len(raw)):
            raise BuildError(f"invalid GLB header: {path.name}")
        n, kind = struct.unpack_from("<II", raw, 12)
        if kind != 0x4e4f534a or n > len(raw) - 20:
            raise BuildError(f"invalid GLB JSON chunk: {path.name}")
        raw = raw[20:20+n].rstrip(b"\x00 \t\r\n")
    try:
        doc = json.loads(raw)
        if doc["asset"]["version"] != "2.0":
            raise ValueError("requires glTF 2.0")
        return doc
    except (ValueError, KeyError, TypeError) as exc:
        raise BuildError(f"invalid glTF: {path.name}: {exc}") from exc


def build_plan(manifest, root, lock):
    check_keys(manifest, {"version", "target", "assets"}, "manifest")
    if manifest.get("version") != VERSION or manifest.get("target") not in {
            "desktop-vulkan", "desktop-gl", "android-gles", "kumo"}:
        raise BuildError("unsupported manifest version/target")
    assets = manifest.get("assets")
    if not isinstance(assets, list) or not assets:
        raise BuildError("manifest needs nonempty assets")
    by_id, paths, hashes = {}, set(), {}

    def add_input(name, deps):
        relative(name)
        if name not in hashes:
            hashes[name] = digest(source_path(root, name))
        deps.add(name)

    def shader_inputs(name, deps):
        if name in deps:
            return
        add_input(name, deps)
        # Strip comments without removing newlines; preprocessor line splicing is
        # deliberately rejected so it cannot hide an untracked include.
        text = source_path(root, name).read_text(encoding="utf-8")
        if "\\\n" in text or "\\\r\n" in text:
            raise BuildError(f"{name}: shader line splicing needs an explicit adapter")
        text = re.sub(r'/\*.*?\*/|//[^\n]*', lambda m: "\n" * m[0].count("\n"), text, flags=re.S)
        for token in INCLUDE.findall(text):
            m = re.fullmatch(r'"([^"\n]+)"', token.strip())
            if not m:
                raise BuildError(f"{name}: only literal quoted local #include is supported: {token}")
            candidate = Path(os.path.normpath((root / name).parent / m[1]))
            try:
                child = candidate.relative_to(root).as_posix()
            except ValueError as exc:
                raise BuildError(f"{name}: include escapes project: {token}") from exc
            shader_inputs(child, deps)

    for item in assets:
        check_keys(item, {"id", "path", "importer", "source", "depends", "inputs", "settings", "validators"}, "asset")
        ident = item.get("id", "")
        if not isinstance(ident, str) or not re.fullmatch(r'[0-9a-f]{32}', ident) or int(ident, 16) == 0 or ident in by_id:
            raise BuildError(f"missing, zero or duplicate asset id (32 lowercase hex): {ident!r}")
        path = relative(item.get("path"))
        # Runtime paths normalize ASCII case. Reject collisions before cooking.
        if path != path.lower() or path in paths or not path.isascii() or len(path) >= 64:
            raise BuildError(f"virtual path must be unique lowercase ASCII, at most 63 bytes: {path}")
        paths.add(path)
        importer = item.get("importer")
        if importer not in TYPES:
            raise BuildError(f"{path}: unsupported importer {importer!r}; adapters are host-only")
        src = relative(item.get("source"))
        check_keys(item.get("settings", {}), {"stage", "glsl330", "essl310", "coordinates", "skeleton", "materials", "color", "units_to_meters", "mips", "model", "root"}, path + " settings")
        settings = dict(item.get("settings", {}))
        validators = item.get("validators", {})
        check_keys(validators, {"min_source_bytes", "max_source_bytes", "source_sha256", "max_artifact_bytes"}, path + " validators")
        for k in ("min_source_bytes", "max_source_bytes", "max_artifact_bytes"):
            if k in validators and (type(validators[k]) is not int or validators[k] < 0):
                raise BuildError(f"{path}: invalid validator {k}")
        deps = set()
        if importer == "shader":
            check_keys(settings, {"stage", "glsl330", "essl310"}, path + " settings")
            if settings.get("stage") not in {"vert", "frag", "comp", "comp_rq"}:
                raise BuildError(f"{path}: shader stage required")
            needed = {"desktop-gl": "glsl330", "android-gles": "essl310"}.get(manifest["target"])
            if needed and not settings.get(needed):
                raise BuildError(f"{path}: {manifest['target']} requires {needed}")
            shader_inputs(src, deps)
            for variant in ("glsl330", "essl310"):
                if settings.get(variant):
                    shader_inputs(relative(settings[variant]), deps)
        else:
            add_input(src, deps)
            if importer == "mesh":
                if set(settings) != set(MESH_SETTINGS) | {"units_to_meters"} or any(settings[k] != v for k, v in MESH_SETTINGS.items()):
                    raise BuildError(f"{path}: explicit static glTF coordinate/skeleton/material/color policies required")
                scale = settings["units_to_meters"]
                if type(scale) not in (int, float) or not math.isfinite(scale) or not 1e-12 <= scale <= 1e12:
                    raise BuildError(f"{path}: invalid units_to_meters")
            elif importer == "texture":
                if settings != {"color": "preserve-encoded", "mips": "encoded-box"}:
                    raise BuildError(f"{path}: explicit encoded color/mip policy required; no implicit gamma conversion")
            elif importer == "material":
                if settings != {"model": "gltf-metallic-roughness", "color": "linear-factors"}:
                    raise BuildError(f"{path}: explicit material/color policies required")
            elif importer == "scene":
                from sage_scene import compile_library
                check_keys(settings, {"root"}, path + " settings")
                compile_library(read_json(source_path(root, src)), settings.get("root"), ident)
            elif settings:
                raise BuildError(f"{path}: importer has no settings")
            if src.lower().endswith((".gltf", ".glb")) and importer in {"mesh", "material"}:
                doc = gltf_document(source_path(root, src))
                if importer == "mesh" and (doc.get("skins") or doc.get("animations") or
                        any(p.get("targets") or p.get("mode", 4) != 4 for m in doc.get("meshes", []) for p in m.get("primitives", []))):
                    raise BuildError(f"{path}: skeleton, animation, morph or non-triangle data requires a reviewed adapter")
                for block in ("buffers", "images"):
                    for ref in doc.get(block, []):
                        uri = ref.get("uri", "")
                        if not uri or uri.startswith("data:"):
                            continue
                        parts = urlsplit(uri)
                        if parts.scheme or parts.netloc or parts.query or parts.fragment:
                            raise BuildError(f"{path}: nonlocal glTF reference: {uri}")
                        candidate = Path(os.path.normpath((root / src).parent / unquote(parts.path)))
                        try:
                            child = candidate.relative_to(root).as_posix()
                        except ValueError as exc:
                            raise BuildError(f"{path}: reference escapes project: {uri}") from exc
                        add_input(child, deps)
            elif importer == "mesh":
                raise BuildError(f"{path}: mesh source must be glTF/GLB")
        inputs = item.get("inputs", [])
        depends = item.get("depends", [])
        if not isinstance(inputs, list) or not all(isinstance(p, str) for p in inputs) or not isinstance(depends, list) or not all(isinstance(p, str) for p in depends):
            raise BuildError(f"{path}: inputs/depends must be lists of strings")
        for extra in inputs:
            add_input(extra, deps)
        size = source_path(root, src).stat().st_size
        if size < validators.get("min_source_bytes", 0) or size > validators.get("max_source_bytes", 1 << 63):
            raise BuildError(f"{path}: source size validator failed")
        if "source_sha256" in validators and hashes[src] != validators["source_sha256"]:
            raise BuildError(f"{path}: source digest validator failed")
        by_id[ident] = {"id": ident, "path": path, "importer": importer, "source": src,
                        "settings": settings, "validators": validators, "depends": sorted(set(depends)),
                        "inputs": {p: hashes[p] for p in sorted(deps)}}
    done, children, degrees = {}, {ident: [] for ident in by_id}, {}
    for ident, recipe in by_id.items():
        degrees[ident] = len(recipe["depends"])
        for dep in recipe["depends"]:
            if dep not in by_id:
                raise BuildError(f"missing asset reference: {dep} (from {ident})")
            children[dep].append(ident)
    ready = [ident for ident, degree in degrees.items() if degree == 0]
    heapq.heapify(ready)
    while ready:
        check_cancel()
        ident = heapq.heappop(ready)
        recipe = dict(by_id[ident])
        recipe["dependencies"] = {dep: done[dep]["key"] for dep in recipe.pop("depends")}
        recipe.update(version=VERSION, target=manifest["target"], toolchain=lock)
        result = {"key": sha(canonical(recipe)), "recipe": recipe}
        done[ident] = result
        for child in children[ident]:
            degrees[child] -= 1
            if degrees[child] == 0:
                heapq.heappush(ready, child)
    if len(done) != len(by_id):
        raise BuildError("asset dependency cycle through " + min(ident for ident in by_id if ident not in done))
    return {"version": VERSION, "target": manifest["target"], "toolchain": lock,
            "assets": [done[ident] for ident in sorted(done)]}


def pack_binding(path, recipe):
    """Cheap binding check on every SHA-verified cache read; native merge fully decodes."""
    with Path(path).open("rb") as stream:
        header = stream.read(64)
        if len(header) != 64:
            raise BuildError("truncated cached pack")
        magic, version, flags, _, toc, toc_bytes, trailer, trailer_bytes, count, chunks, align, size = struct.unpack("<8sIIQIIQIIIIQ", header)
        if (magic, version, flags, count, toc, align, size) != (b"SAGEPAK2", 2, 1, 1, 64, 4096, Path(path).stat().st_size):
            raise BuildError("invalid one-asset cached pack header")
        if toc_bytes != 56 + chunks * 24 or trailer_bytes < 33 or trailer + trailer_bytes != size:
            raise BuildError("invalid cached pack bounds")
        stream.seek(72)
        if struct.unpack("<I", stream.read(4))[0] != TYPES[recipe["importer"]]:
            raise BuildError("cached artifact type differs from recipe")
        stream.seek(trailer)
        raw = stream.read(trailer_bytes)
        tag, n, off, guid_off = struct.unpack_from("<IIII", raw)
        if (tag, n, off) != (0x32475254, 1, 0) or guid_off + 16 != len(raw):
            raise BuildError("invalid cached identity trailer")
        if raw[16:guid_off] != recipe["path"].encode() + b"\0":
            raise BuildError("cached virtual path differs from recipe")
        lo, hi = struct.unpack_from("<QQ", raw, guid_off)
        if f"{hi:016x}{lo:016x}" != recipe["id"]:
            raise BuildError("cached identity differs from recipe")


class Cache:
    def __init__(self, root, shared=False):
        self.root = Path(root).resolve()
        self.shared = shared

    def publication_parent(self, dest):
        if not self.shared:
            dest.parent.mkdir(parents=True, exist_ok=True)
            return
        # Existing shared trees keep the administrator's ACL/ownership policy.
        # New directories inherit a common group through SGID, including shards
        # first created by different users. Do not override an existing root.
        for directory in (self.root, self.root / "entries", dest.parent):
            try:
                directory.mkdir(parents=True, mode=0o2770)
            except FileExistsError:
                continue
            if os.name == "posix":
                directory.chmod(0o2770)

    def entry(self, key):
        return self.root / "entries" / key[:2] / key

    def load(self, job):
        dest = self.entry(job["key"])
        try:
            record = read_json(dest / "record.json")
            if not isinstance(record, dict):
                raise BuildError("cache record must be an object")
            path = dest / "artifact.sagepack"
            if (record.get("version") != VERSION or record.get("key") != job["key"] or
                    record.get("recipe") != job["recipe"] or record.get("bytes") != path.stat().st_size or
                    record.get("sha256") != digest(path)):
                raise BuildError("cache recipe or digest mismatch")
            pack_binding(path, job["recipe"])
            if path.stat().st_size > job["recipe"]["validators"].get("max_artifact_bytes", 1 << 63):
                raise BuildError("artifact size validator failed")
            return path, record
        except FileNotFoundError:
            if not dest.exists():
                return None
        except (BuildError, ValueError, KeyError, TypeError, struct.error):
            pass
        # Quarantine a damaged immutable entry. No lock to strand on interruption.
        try:
            dest.rename(dest.with_name("corrupt-" + dest.name + "-" + uuid.uuid4().hex))
        except FileNotFoundError:
            pass
        return None

    def publish(self, job, artifact):
        pack_binding(artifact, job["recipe"])
        size = artifact.stat().st_size
        if size > job["recipe"]["validators"].get("max_artifact_bytes", 1 << 63):
            raise BuildError("artifact size validator failed: " + job["recipe"]["path"])
        record = {"version": VERSION, "key": job["key"], "recipe": job["recipe"], "sha256": digest(artifact), "bytes": size}
        existing = self.load(job)
        if existing:
            if existing[1] != record:
                raise BuildError("nonreproducible output for recipe " + job["key"])
            return existing
        dest = self.entry(job["key"])
        self.publication_parent(dest)
        if self.shared:
            # mkdir's inherited ACL also matters on Windows: mkdtemp's private
            # 0700 ACL would make a published result inaccessible to peers.
            staging = dest.parent / (".pending-" + uuid.uuid4().hex)
            staging.mkdir(mode=0o770)
        else:
            staging = Path(tempfile.mkdtemp(prefix=".pending-", dir=dest.parent))
        try:
            shutil.copyfile(artifact, staging / "artifact.sagepack")
            if digest(staging / "artifact.sagepack") != record["sha256"]:
                raise BuildError("artifact changed during cache publication")
            atomic_write(staging / "record.json", canonical(record))
            if self.shared and os.name == "posix":
                (staging / "artifact.sagepack").chmod(0o640)
                (staging / "record.json").chmod(0o640)
                staging.chmod(0o750)
            with (staging / "artifact.sagepack").open("rb") as stream:
                os.fsync(stream.fileno())
            sync_directory(staging)
            for _ in range(3):
                try:
                    staging.rename(dest)
                    sync_directory(dest.parent)
                    return dest / "artifact.sagepack", record
                except OSError:
                    existing = self.load(job)
                    if existing:
                        if existing[1] != record:
                            raise BuildError("nonreproducible output for recipe " + job["key"])
                        return existing
            raise BuildError("cache publication did not converge: " + job["key"])
        finally:
            shutil.rmtree(staging, ignore_errors=True)


def cook(job, root, packer, glslc, timeout, work):
    recipe = job["recipe"]
    with tempfile.TemporaryDirectory(prefix="cook-", dir=work) as tmp:
        snapshot = Path(tmp) / "project"
        snapshot.mkdir()
        for name, expected in recipe["inputs"].items():
            check_cancel()
            path = snapshot / name
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source_path(root, name), path)
            if digest(path) != expected:
                raise BuildError(f"source changed during build: {name}; retry against a stable checkout")
        artifact = Path(tmp) / "artifact.sagepack"
        src, path, importer = recipe["source"], recipe["path"], recipe["importer"]
        settings = recipe["settings"]
        cmd = [packer, "--output", artifact, "--jobs", "1"]
        if importer == "shader":
            spv = Path(tmp) / "shader.spv"
            stage = settings["stage"]
            compiler = [glslc, "--target-env=" + ("vulkan1.2" if stage == "comp_rq" else "vulkan1.1"),
                        "-O", "-DSAGE_FP16=1", "-fshader-stage=" + ("comp" if stage == "comp_rq" else stage)]
            if stage == "comp_rq":
                compiler += ["--target-spv=spv1.4"]
            run(compiler + [src, "-o", spv], snapshot, timeout)
            cmd += ["--shader-binary", path, stage, spv, settings.get("glsl330") or "-", settings.get("essl310") or "-"]
        elif importer == "scene":
            from sage_scene import compile_library
            data, _ = compile_library(read_json(snapshot / src), settings["root"], recipe["id"])
            cooked = Path(tmp) / "scene.wld"
            cooked.write_bytes(data)
            cmd += ["--scene", path, cooked]
        else:
            cmd += ["--" + importer, path, src]
        if importer == "mesh":
            cmd += ["--mesh-units", path, str(settings["units_to_meters"])]
        cmd += ["--asset-id", path, recipe["id"]]
        run(cmd, snapshot, timeout)
        run([packer, "--validate", artifact], snapshot, timeout)
        yield_path = Path(work) / (job["key"] + "-" + uuid.uuid4().hex + ".sagepack")
        shutil.move(artifact, yield_path)
        return yield_path


def explanations(plan, previous):
    before = {j["recipe"]["id"]: j for j in (previous or {}).get("assets", [])}
    reasons = {}
    for job in plan["assets"]:
        recipe = job["recipe"]
        old = before.pop(recipe["id"], None)
        if not old:
            why = ["new asset"]
        else:
            prior = old["recipe"]
            why = ["input: " + p for p in sorted(set(recipe["inputs"]) | set(prior["inputs"]))
                   if recipe["inputs"].get(p) != prior["inputs"].get(p)]
            why += ["dependency: " + ident for ident in sorted(set(recipe["dependencies"]) | set(prior["dependencies"]))
                    if recipe["dependencies"].get(ident) != prior["dependencies"].get(ident)]
            why += [k for k in sorted(set(recipe) - {"inputs", "dependencies"}) if recipe[k] != prior.get(k)]
        reasons[recipe["id"]] = why
    reasons.update({ident: ["removed asset"] for ident in before})
    return reasons


def build(args, root, plan, packer, glslc):
    local = Cache(args.cache)
    shared = Cache(args.shared_cache, shared=True) if args.shared_cache and not args.offline else None
    if shared and shared.root == local.root:
        raise BuildError("local and shared caches must differ")
    if args.jobs < 1 or args.jobs > 64:
        raise BuildError("jobs must be in 1..64")
    inputs = {source_path(root, p) for j in plan["assets"] for p in j["recipe"]["inputs"]}
    protected = inputs | {args.manifest.resolve(), args.lock.resolve(), packer, Path(__file__).resolve()}
    if glslc:
        protected.add(glslc)
    destinations = [p.resolve() for p in (args.output, args.receipt, args.report) if p]
    if len(destinations) != len(set(destinations)) or any(p in protected for p in destinations):
        raise BuildError("outputs must be distinct and cannot overwrite an input, manifest, lock or tool")
    shard, shards = (int(p) for p in args.shard.split("/"))
    if shards < 1 or shard < 0 or shard >= shards or (shards != 1 and not args.cook_only):
        raise BuildError("shard must be I/N with 0 <= I < N; sharded builds require --cook-only")
    selected = [j for j in plan["assets"] if int(j["key"], 16) % shards == shard]
    start = time.monotonic()
    results, statuses, warnings = {}, {}, []
    guard = threading.Lock()
    with tempfile.TemporaryDirectory(prefix="sage-build-") as tmp:
        def worker(job):
            check_cancel()
            found = local.load(job)
            status = "local-hit"
            if not found and shared:
                try:
                    found = shared.load(job)
                    if found:
                        found = local.publish(job, found[0])
                        status = "shared-hit"
                except OSError as exc:
                    with guard:
                        warnings.append("shared cache unavailable: " + str(exc))
            if not found:
                if args.cache_only:
                    raise BuildError("cache-only miss: " + job["recipe"]["path"])
                artifact = cook(job, root, packer, glslc, args.timeout, tmp)
                try:
                    found = local.publish(job, artifact)
                finally:
                    artifact.unlink(missing_ok=True)
                status = "cooked"
            if shared:
                try:
                    shared.publish(job, found[0])
                except OSError as exc:
                    with guard:
                        warnings.append("shared cache publication unavailable: " + str(exc))
            return job["key"], found, status
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = set()
            jobs = iter(selected)
            try:
                while True:
                    check_cancel()
                    while len(pending) < args.jobs:
                        job = next(jobs, None)
                        if job is None:
                            break
                        pending.add(pool.submit(worker, job))
                    if not pending:
                        break
                    finished, pending = concurrent.futures.wait(pending, timeout=.1, return_when=concurrent.futures.FIRST_COMPLETED)
                    for future in finished:
                        key, found, status = future.result()
                        results[key] = found
                        statuses[key] = status
            except BaseException:
                CANCEL.set()
                for future in pending:
                    future.cancel()
                raise
        # Revalidate all input hashes and pins before committing a result. This
        # also detects edits after a worker copied its private input snapshot.
        all_inputs = {name: expected for job in plan["assets"] for name, expected in job["recipe"]["inputs"].items()}
        for name, expected in all_inputs.items():
            if digest(source_path(root, name)) != expected:
                raise BuildError("source changed during build: " + name)
        verify_tools(plan["toolchain"], packer, glslc, any(j["recipe"]["importer"] == "shader" for j in selected))
        receipt = dict(plan)
        receipt["artifacts"] = [{"key": j["key"], "sha256": results[j["key"]][1]["sha256"],
                                 "bytes": results[j["key"]][1]["bytes"]} for j in selected]
        if not args.cook_only:
            if not args.output:
                raise BuildError("build requires --output or --cook-only")
            output = Path(args.output).resolve()
            output.parent.mkdir(parents=True, exist_ok=True)
            fd, temp = tempfile.mkstemp(prefix=".sage-pack-", dir=output.parent)
            os.close(fd)
            try:
                listing = Path(tmp) / "cooked.txt"
                listing.write_text("".join(str(results[j["key"]][0]) + "\n" for j in selected), encoding="utf-8")
                run([packer, "--output", temp, "--cooked-list", listing], root, args.timeout)
                run([packer, "--validate", temp], root, args.timeout)
                receipt["pack"] = {"sha256": digest(temp), "bytes": Path(temp).stat().st_size}
                check_cancel()
                os.replace(temp, output)
            finally:
                Path(temp).unlink(missing_ok=True)
        if args.receipt:
            atomic_write(args.receipt, canonical(receipt))
        report = {"version": VERSION, "seconds": time.monotonic() - start, "selected": len(selected),
                  "counts": {s: sum(v == s for v in statuses.values()) for s in ("cooked", "local-hit", "shared-hit")},
                  "warnings": sorted(set(warnings)), "shard": args.shard,
                  "changes": explanations(plan, read_json(args.previous) if args.previous else None)}
        if args.report:
            atomic_write(args.report, canonical(report))
        print(json.dumps({k: report[k] for k in ("seconds", "selected", "counts", "warnings")}, sort_keys=True))
        return receipt, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("pin", help="explicitly pin the tool binaries and this driver")
    p.add_argument("--packer", type=Path, required=True)
    p.add_argument("--glslc", type=Path)
    p.add_argument("--name", required=True)
    p.add_argument("--output", type=Path, required=True)
    for command in ("plan", "build"):
        p = sub.add_parser(command)
        p.add_argument("manifest", type=Path)
        p.add_argument("--root", type=Path, help="default: manifest directory")
        p.add_argument("--lock", type=Path, required=True)
        p.add_argument("--packer", type=Path, required=True)
        p.add_argument("--glslc", type=Path)
        p.add_argument("--previous", type=Path, help="previous plan/receipt for dependency explanations")
        p.add_argument("--output", type=Path)
        if command == "build":
            p.add_argument("--cache", type=Path, required=True)
            p.add_argument("--shared-cache", type=Path)
            p.add_argument("--offline", action="store_true", help="do not access shared cache")
            p.add_argument("--cache-only", action="store_true", help="fail rather than cook a miss")
            p.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 8))
            p.add_argument("--timeout", type=float, default=300)
            p.add_argument("--shard", default="0/1", help="deterministic distributed worker shard I/N")
            p.add_argument("--cook-only", action="store_true")
            p.add_argument("--receipt", type=Path)
            p.add_argument("--report", type=Path)
    args = parser.parse_args()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: CANCEL.set())
    try:
        if args.command == "pin":
            if args.output.resolve() in {args.packer.resolve(), Path(__file__).resolve(), args.glslc.resolve() if args.glslc else None}:
                raise BuildError("pin output cannot overwrite a tool")
            atomic_write(args.output, canonical(pin(args.packer.resolve(), args.glslc.resolve() if args.glslc else None, args.name)))
            return 0
        root = (args.root or args.manifest.parent).resolve()
        lock = read_json(args.lock)
        packer = args.packer.resolve()
        glslc = args.glslc.resolve() if args.glslc else None
        plan = build_plan(read_json(args.manifest), root, lock)
        verify_tools(lock, packer, glslc, any(j["recipe"]["importer"] == "shader" for j in plan["assets"]))
        if args.command == "plan":
            out = dict(plan)
            if args.previous:
                out["changes"] = explanations(plan, read_json(args.previous))
            if args.output:
                protected = {source_path(root, p) for j in plan["assets"] for p in j["recipe"]["inputs"]}
                protected.update({args.manifest.resolve(), args.lock.resolve(), packer, Path(__file__).resolve(), glslc})
                if args.output.resolve() in protected:
                    raise BuildError("plan output cannot overwrite an input/manifest/lock/tool")
                atomic_write(args.output, canonical(out))
            else:
                sys.stdout.buffer.write(canonical(out))
        else:
            if not math.isfinite(args.timeout) or args.timeout <= 0:
                raise BuildError("timeout must be positive and finite")
            build(args, root, plan, packer, glslc)
        return 0
    except Cancelled as exc:
        print("sage_build: " + str(exc), file=sys.stderr)
        return 130
    except (BuildError, OSError, ValueError, TypeError, KeyError, RecursionError) as exc:
        print("sage_build: " + str(exc), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
