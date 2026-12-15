#!/usr/bin/env python3
"""Build MarbleCourse (SAGE 3D gameplay example).

Steps:
  1. Resolve host tool locations (configurable; defaults are relative to this
     project and the SAGE checkout that contains it).
  2. Cook scenes/course_01.scene.json -> Build/scene/course_01.sagebin with the
     SAGE scene cooker (canonical S3 SAGEBIN1 scene).
  3. `fude check` then `fude build` every project Waka module and pure-Luau
     package module against the matching generated bindings digest; JSON
     diagnostics are inspected so the gate is zero errors AND zero warnings,
     not just a process exit status.
  4. Compile the vendored React-Lua dependency stack (react-shims, react-ui,
     react/scheduler/shared/react-reconciler) in package mode -> pkg/ modules.
  5. Write the cooked host manifest Build/app/manifest from project.toml
     (manifest_version/app_id/scene/spawn/fixed/attach/alias).
  6. Pack scripts, pkg/ modules, cooked scene, manifest and the SageRender3D
     + UI shaders from the SAGE checkout into Build/marble_course.sagepack
     (SAGEPAK2).

Tool locations can be overridden with --sage-root, --sage-build, --fude,
--sage-pack, --scene-cook, or the SAGE_ROOT / SAGE_BUILD environment
variables. No external 3D art is required.
"""
import argparse
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parent


class BuildError(Exception):
    pass


def parse_toml_subset(text, path):
    """Minimal TOML reader for this project file: [section], string, int,
    and arrays of strings spanning multiple lines."""
    data = {}
    section = None
    pending = ""
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = ""
        in_str = False
        escaped = False
        for ch in raw:
            if in_str:
                line += ch
                if escaped:
                    escaped = False
                elif ch == "\\":
                    escaped = True
                elif ch == '"':
                    in_str = False
            elif ch == '"':
                in_str = True
                line += ch
            elif ch == "#":
                break
            else:
                line += ch
        line = pending + line.strip()
        if in_str or line.count("[") > line.count("]"):
            pending = line
            continue
        pending = ""
        line = line.strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip()
            data.setdefault(section, {})
            continue
        if "=" not in line:
            raise BuildError(f"{path}:{lineno}: cannot parse line: {raw.strip()}")
        key, value = line.split("=", 1)
        if section is None:
            raise BuildError(f"{path}:{lineno}: key outside a section")
        value = value.strip()
        if value.startswith('"'):
            parsed = json.loads(value)
        elif value.startswith("["):
            # TOML allows trailing commas in arrays; JSON does not.
            parsed = json.loads(re.sub(r",\s*\]", "]", value))
        else:
            try:
                parsed = int(value, 0)
            except ValueError as exc:
                raise BuildError(f"{path}:{lineno}: unsupported value: {value}") from exc
        data[section][key.strip()] = parsed
    if pending:
        raise BuildError(f"{path}: unterminated value")
    return data


def default_sage_root():
    env = os.environ.get("SAGE_ROOT")
    if env:
        return Path(env).resolve()
    parent = PROJECT_ROOT.parent
    if (parent / "CMakeLists.txt").is_file() and (parent / "shaders").is_dir():
        return parent
    raise BuildError(
        "cannot locate the SAGE checkout; pass --sage-root or set SAGE_ROOT")


def run(argv, cwd=None):
    proc = subprocess.run([str(a) for a in argv], cwd=str(cwd) if cwd else None,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return proc.returncode, proc.stdout, proc.stderr


def require_tool(path, what):
    if not Path(path).is_file():
        raise BuildError(f"missing {what}: {path}")
    return str(path)


def fude_gate(fude, mode, source_rel, project_root, digest_dir, digest_name, out_path=None):
    cmd = [fude, mode, source_rel, "--root", str(project_root),
           "--root", str(digest_dir), "--sage-digest", digest_name, "--format=json"]
    if out_path is not None:
        cmd += ["-o", str(out_path)]
    rc, out, err = run(cmd, cwd=project_root)
    diagnostics = []
    try:
        payload = json.loads(out) if out.strip() else None
    except json.JSONDecodeError:
        payload = None
    if isinstance(payload, dict):
        diagnostics = payload.get("diagnostics", [])
    if rc != 0 or diagnostics or payload is None:
        detail = json.dumps(payload, indent=2) if payload is not None else (out + err)
        raise BuildError(f"fude {mode} failed for {source_rel} (exit {rc}):\n{detail}")
    return len(diagnostics)


def parse_hook(value):
    if ":" not in value:
        raise BuildError(f"hook spec must be module:function: {value!r}")
    module, fn = value.split(":", 1)
    if not module or not fn:
        raise BuildError(f"hook spec must be module:function: {value!r}")
    return module, fn


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sage-root", type=Path, default=None)
    parser.add_argument("--sage-build", type=Path, default=None)
    parser.add_argument("--fude", type=Path, default=None)
    parser.add_argument("--sage-pack", type=Path, default=None)
    parser.add_argument("--scene-cook", type=Path, default=None)
    args = parser.parse_args()

    try:
        project = parse_toml_subset((PROJECT_ROOT / "project.toml").read_text(encoding="utf-8"),
                                    PROJECT_ROOT / "project.toml")
        app = project["app"]
        scene_cfg = project["scene"]
        script_cfg = project.get("scripts", {})

        sage_root = (args.sage_root or default_sage_root()).resolve()
        sage_build = (args.sage_build or Path(os.environ.get("SAGE_BUILD", sage_root / "build"))).resolve()
        fude = require_tool(args.fude or (sage_build / "fude"), "fude")
        sage_pack = require_tool(args.sage_pack or (sage_build / "sage_pack"), "sage_pack")
        scene_cook = require_tool(args.scene_cook or (sage_build / "sage_scene_cook"), "sage_scene_cook")
        digest_dir = sage_build / "generated" / "waka"
        digest_name = "sage.digest.waka"
        require_tool(digest_dir / digest_name, "generated sage.digest.waka")

        build_dir = PROJECT_ROOT / "Build"
        scene_out_dir = build_dir / "scene"
        script_out_dir = build_dir / "scripts"
        manifest_out_dir = build_dir / "app"
        for d in (scene_out_dir, script_out_dir, manifest_out_dir):
            d.mkdir(parents=True, exist_ok=True)

        # 1. Cook the S3 scene.
        scene_source = PROJECT_ROOT / scene_cfg["source"]
        if not scene_source.is_file():
            raise BuildError(f"missing scene source: {scene_source}")
        scene_bin = scene_out_dir / (Path(app["scene"]).name + ".sagebin")
        rc, out, err = run([scene_cook, scene_source, scene_bin], cwd=PROJECT_ROOT)
        if rc != 0:
            raise BuildError(f"sage_scene_cook failed ({rc}):\n{out}{err}")
        print(out.strip())

        # 2. Check and compile every project module (.waka = Waka, .luau =
        #    pure-Luau package) with a zero-diagnostics gate.
        waka_root = sage_root / "vendor" / "waka"
        pkg_roots = [
            waka_root / "vendor" / "react-lua",
            waka_root / "packages",
            waka_root / "packages" / "react-shims",
        ]
        react_aliases = [
            ("@pkg/@jsdotlua/luau-polyfill", "luau_polyfill.luau"),
            ("@pkg/@jsdotlua/promise", "promise.luau"),
            ("@pkg/@jsdotlua/shared", "shared/src/init.luau"),
            ("@pkg/@jsdotlua/scheduler", "scheduler/src/init.luau"),
            ("@pkg/@jsdotlua/react", "react/src/init.luau"),
            ("@pkg/@jsdotlua/react-reconciler", "react-reconciler/src/init.luau"),
            ("@pkg/@waka/react-ui", "react-ui/init.luau"),
            ("@pkg/@waka/ui-motion", "ui-motion/init.luau"),
            ("@pkg/@waka/ui-nav", "ui-nav/init.luau"),
            ("@pkg/@waka/ui-kit", "ui-kit/init.luau"),
            ("@pkg/@waka/ui-shell", "ui-shell/init.luau"),
            ("@pkg/@waka/save", "save/init.luau"),
        ]
        alias_flags = []
        for al, target in react_aliases:
            alias_flags += ["--alias", f"{al}={target}"]
        waka_alias_flags = ["--alias", "@hud=scripts/hud_api.luau"]
        if not (PROJECT_ROOT / "scripts" / "hud_api.luau").is_file():
            raise BuildError("missing compile-time HUD declaration scripts/hud_api.luau")
        cache_dir = build_dir / "fude-cache"
        cache_dir.mkdir(parents=True, exist_ok=True)

        def fude_run(mode, src_rel, roots, extra_flags, out_path=None):
            cmd = [fude, mode, src_rel]
            for r in roots:
                cmd += ["--root", str(r)]
            cmd += ["--sage-digest", digest_name, "--format=json", *extra_flags]
            if out_path is not None:
                cmd += ["--cache-dir", str(cache_dir), "-o", str(out_path)]
            rc, out, err = run(cmd, cwd=PROJECT_ROOT)
            payload = None
            try:
                payload = json.loads(out) if out.strip() else None
            except json.JSONDecodeError:
                payload = None
            diagnostics = payload.get("diagnostics", []) if isinstance(payload, dict) else None
            if rc != 0 or payload is None or diagnostics:
                detail = json.dumps(payload, indent=2) if payload is not None else (out + err)
                raise BuildError(f"fude {mode} failed for {src_rel} (exit {rc}):\n{detail}")
            return len(diagnostics)

        sources = script_cfg.get("sources", [])
        if not sources:
            raise BuildError("project.toml declares no scripts.sources")
        compiled = []
        for rel in sources:
            rel_path = Path(rel)
            if rel_path.is_absolute() or ".." in rel_path.parts or rel_path.suffix not in (".waka", ".luau"):
                raise BuildError(f"invalid script source path: {rel}")
            if not (PROJECT_ROOT / rel_path).is_file():
                raise BuildError(f"missing script source: {rel_path}")
            mod_name = rel_path.with_suffix("").as_posix()
            out_wak = script_out_dir / (rel_path.stem + ".wak")
            if rel_path.suffix == ".waka":
                roots = [PROJECT_ROOT, digest_dir]
                extra = waka_alias_flags
            else:
                roots = [PROJECT_ROOT, digest_dir, *pkg_roots]
                extra = ["--package", *alias_flags]
            fude_run("check", rel_path.as_posix(), roots, extra)
            build_extra = list(extra)
            if rel_path.suffix == ".luau":
                build_extra += ["--strip-meta", "--strip-debug"]
            fude_run("build", rel_path.as_posix(), roots, build_extra, out_wak)
            compiled.append((mod_name, out_wak))
            print(f"script {rel} -> {mod_name} ({out_wak.stat().st_size} bytes, zero diagnostics)")

        # 3. Compile the vendored React-Lua stack as lazy pkg/ modules.
        package_sources = []
        for name in ("luau_polyfill.luau", "promise.luau"):
            package_sources.append((name, waka_root / "packages" / "react-shims" / name))
        for pth in sorted((waka_root / "packages" / "react-ui").glob("*.luau")):
            package_sources.append((f"react-ui/{pth.name}", pth))
        for pkg in ("shared", "scheduler", "react", "react-reconciler"):
            base = waka_root / "vendor" / "react-lua" / pkg / "src"
            if not base.is_dir():
                raise BuildError(f"missing vendored react-lua source: {base}")
            for pth in sorted(base.rglob("*.luau")):
                rel = pth.relative_to(waka_root / "vendor" / "react-lua").as_posix()
                if "ReactFiberHostConfig.test.luau" in rel:
                    continue
                package_sources.append((rel, pth))
        pkg_out_dir = build_dir / "pkg"
        pkg_out_dir.mkdir(parents=True, exist_ok=True)

        # Runtime package module names drop the react-lua "/src/" segment so
        # every vpath stays within the packer's 63-byte path limit; relative
        # requires inside each package stay consistent with the shortened names.
        def packaged_name(rel):
            for prefix in ("shared/", "scheduler/", "react/", "react-reconciler/"):
                if rel.startswith(prefix + "src/"):
                    return prefix + rel[len(prefix) + 4:]
            return rel

        pkg_roots_all = [PROJECT_ROOT, digest_dir, *pkg_roots]

        def compile_package(item):
            rel, src_path = item
            mod_name = packaged_name(rel)
            out_wak = pkg_out_dir / (mod_name[:-5] + ".wak")
            out_wak.parent.mkdir(parents=True, exist_ok=True)
            cmd = [fude, "build", str(src_path), "--package", "--strip-meta", "--strip-debug"]
            for r in pkg_roots_all:
                cmd += ["--root", str(r)]
            cmd += ["--sage-digest", digest_name, "--format=json", *alias_flags,
                    "--cache-dir", str(cache_dir), "-o", str(out_wak)]
            rc, out, err = run(cmd, cwd=PROJECT_ROOT)
            payload = None
            try:
                payload = json.loads(out) if out.strip() else None
            except json.JSONDecodeError:
                payload = None
            diagnostics = payload.get("diagnostics", []) if isinstance(payload, dict) else None
            if rc != 0 or payload is None or diagnostics:
                detail = json.dumps(payload, indent=2) if payload is not None else (out + err)
                raise BuildError(f"package build failed for {rel} (exit {rc}):\n{detail}")
            return (f"pkg/{mod_name[:-5] + '.wak'}", out_wak)

        with ThreadPoolExecutor(max_workers=8) as pool:
            compiled_packages = list(pool.map(compile_package, package_sources))
        print(f"packages: {len(compiled_packages)} React-Lua modules compiled with zero diagnostics")

        # 4. Write the cooked app manifest.
        manifest_lines = [
            "manifest_version=1",
            f"app_id={app['id']}",
            f"scene={app['scene']}",
        ]
        for hook in script_cfg.get("spawn", []):
            module, fn = parse_hook(hook)
            manifest_lines.append(f"spawn={module}:{fn}")
        for hook in script_cfg.get("fixed", []):
            module, fn = parse_hook(hook)
            manifest_lines.append(f"fixed={module}:{fn}")
        for spec in script_cfg.get("attach", []):
            if spec.count(":") != 2:
                raise BuildError(f"attach entry must be schema:module:tag: {spec!r}")
            manifest_lines.append(f"attach={spec}")
        for spec in script_cfg.get("alias", []):
            if ":" not in spec or not spec.startswith("@"):
                raise BuildError(f"alias entry must be @name:module: {spec!r}")
            manifest_lines.append(f"alias={spec}")
        manifest_path = manifest_out_dir / "manifest"
        manifest_path.write_text("\n".join(manifest_lines) + "\n", encoding="utf-8")

        # 5. Pack SAGEPAK2: shaders, cooked scene, scripts, pkg/ modules, manifest.
        pack_path = build_dir / app["pack"]
        shaders = sage_root / "shaders"

        def shader_file(name):
            p = shaders / name
            if not p.is_file():
                raise BuildError(f"missing SAGE shader source: {p}")
            return str(p)

        cmd = [sage_pack, "--output", str(pack_path)]
        for vp, stage, base in [
            ("shaders/r3d_shadow.vert", "vert", "sage_r3d_shadow.vert"),
            ("shaders/r3d_shadow.frag", "frag", "sage_r3d_shadow.frag"),
            ("shaders/r3d_debug.vert", "vert", "sage_r3d_debug.vert"),
            ("shaders/r3d_debug.frag", "frag", "sage_r3d_debug.frag"),
            ("shaders/r3d_post.vert", "vert", "sage_r3d_post.vert"),
        ]:
            cmd += ["--shader", vp, stage, shader_file(base),
                    shader_file(base + ".glsl330"), shader_file(base + ".essl310")]
        for vp, stage, s2l in [
            ("shaders/r3d_pbr.vert", "vert", "sage_r3d_pbr.vert.s2l"),
            ("shaders/r3d_pbr.frag", "frag", "sage_r3d_pbr.frag.s2l"),
            ("shaders/r3d_post.frag", "frag", "sage_r3d_post.frag.s2l"),
        ]:
            cmd += ["--s2l", vp, stage, shader_file(s2l)]
        for vp, stage, base in [
            ("shaders/ui.vert", "vert", "sage_ui.vert"),
            ("shaders/ui.frag", "frag", "sage_ui.frag"),
        ]:
            cmd += ["--shader", vp, stage, shader_file(base),
                    shader_file(base + ".glsl330"), shader_file(base + ".essl310")]
        cmd += ["--scene", app["scene"], str(scene_bin)]
        for mod_name, out_wak in compiled:
            cmd += ["--script", mod_name, str(out_wak)]
        for vp, out_wak in compiled_packages:
            cmd += ["--script", vp, str(out_wak)]
        cmd += ["--blob", app["manifest"], str(manifest_path)]

        rc, out, err = run(cmd, cwd=PROJECT_ROOT)
        if rc != 0 or not pack_path.is_file():
            raise BuildError(f"sage_pack failed ({rc}):\n{out}{err}")
        if out.strip():
            print(out.strip())
        print(f"packed {pack_path} ({pack_path.stat().st_size} bytes)")
        return 0
    except BuildError as exc:
        print(f"build_marble: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
