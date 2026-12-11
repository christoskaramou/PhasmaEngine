"""Launch any PhasmaEngine Rendering Refresher scene lab in PhasmaEditor or PhasmaPlayer.
Serializes concurrent launches via an exclusive lockfile and atomically commits a recoverable
on-disk backup of phasma_settings.json (or absence marker) before modifying it.

Examples:
  python docs/rendering-refresher/pe-labs/run_scene_lab.py 01_rendergraph_fault --api vulkan
  python docs/rendering-refresher/pe-labs/run_scene_lab.py 02_shadow_bias_fault --api vulkan --app editor
  python docs/rendering-refresher/pe-labs/run_scene_lab.py 03_pipeline_overlay_ok --api dx12 --display 1
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

LAB_ROOT = Path(__file__).resolve().parent
ENGINE_ROOT = LAB_ROOT.parents[2]
SCENES_DIR = LAB_ROOT / "Assets" / "Scenes"


def find_exe(build_dir: Path, config: str, app: str) -> Path:
    suffix = ".exe" if os.name == "nt" else ""
    exe_name = f"PhasmaEditor{suffix}" if app == "editor" else f"PhasmaPlayer{suffix}"
    fallback_name = f"PhasmaPlayer{suffix}" if app == "editor" else f"PhasmaEditor{suffix}"
    search_dirs = [build_dir / config]
    if os.name != "nt":
        search_dirs.append(build_dir)
    for d in search_dirs:
        candidate = d / exe_name
        if candidate.exists():
            return candidate
    for d in search_dirs:
        fallback = d / fallback_name
        if fallback.exists():
            print(f"[Lab] {exe_name} not found in {d}; using {fallback_name}")
            return fallback
    raise FileNotFoundError(f"Could not find {exe_name} in {build_dir / config}. Build PhasmaEditor/PhasmaPlayer first.")


def acquire_lock(lock_path: Path) -> int:
    try:
        fd = os.open(str(lock_path), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        os.write(fd, f"{os.getpid()}\n".encode("ascii"))
        return fd
    except FileExistsError:
        holder = ""
        try:
            holder = lock_path.read_text(encoding="ascii", errors="replace").strip()
        except OSError:
            pass
        raise RuntimeError(
            f"Another run_scene_lab.py instance is active in {lock_path.parent} (pid={holder or 'unknown'}). "
            f"Close it first, or delete stale lockfile {lock_path} if it crashed."
        )


def release_lock(fd: int, lock_path: Path) -> None:
    try:
        os.close(fd)
    except OSError:
        pass
    try:
        lock_path.unlink(missing_ok=True)
    except OSError:
        pass


def atomic_copy_file(src: Path, dst: Path) -> None:
    tmp = dst.with_name(dst.name + ".tmp")
    try:
        shutil.copy2(src, tmp)
        os.replace(tmp, dst)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def atomic_write_text(dst: Path, text: str, encoding: str = "utf-8") -> None:
    tmp = dst.with_name(dst.name + ".tmp")
    try:
        tmp.write_bytes(text.encode(encoding))
        os.replace(tmp, dst)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def normalize_path_value(val: str, base_dir: Path) -> str:
    if not isinstance(val, str) or not val:
        return ""
    p = Path(val)
    if not p.is_absolute():
        p = base_dir / p
    return os.path.normcase(p.resolve().as_posix())


def normalize_settings_dict(raw: dict, base_dir: Path) -> dict:
    out = dict(raw)
    proj_raw = raw.get("project_path")
    if isinstance(proj_raw, str) and proj_raw:
        proj_p = Path(proj_raw)
        proj_root = proj_p.resolve() if proj_p.is_absolute() else (base_dir / proj_p).resolve()
        out["project_path"] = os.path.normcase(proj_root.as_posix())
    else:
        proj_root = LAB_ROOT.resolve()
    if isinstance(raw.get("project_manifest"), str):
        out["project_manifest"] = normalize_path_value(raw["project_manifest"], base_dir)
    if isinstance(raw.get("startup_scene"), str):
        out["startup_scene"] = normalize_path_value(raw["startup_scene"], proj_root)
    return out


def settings_match_expected(current_bytes: bytes, expected_bytes: bytes, base_dir: Path) -> bool:
    if current_bytes == expected_bytes:
        return True
    try:
        cur = json.loads(current_bytes.decode("utf-8"))
        exp = json.loads(expected_bytes.decode("utf-8"))
    except Exception:
        return False
    if not isinstance(cur, dict) or not isinstance(exp, dict):
        return False
    return normalize_settings_dict(cur, base_dir) == normalize_settings_dict(exp, base_dir)


def unique_preserved_path(target_path: Path) -> Path:
    ts = time.strftime("%Y%m%d_%H%M%S")
    pid = os.getpid()
    base = f"{target_path.name}.pre_lab_backup.{ts}.{pid}"
    candidate = target_path.with_name(base)
    idx = 1
    while candidate.exists():
        candidate = target_path.with_name(f"{base}.{idx}")
        idx += 1
    return candidate


def restore_from_disk_backup(
    settings_path: Path,
    backup_path: Path,
    absent_marker: Path,
    expected_path: Path,
) -> None:
    if not backup_path.exists() and not absent_marker.exists():
        expected_path.unlink(missing_ok=True)
        return

    base_dir = settings_path.parent
    expected_bytes = expected_path.read_bytes() if expected_path.exists() else None

    # Check if an external process (e.g. a regular PhasmaEditor or Launcher) wrote different
    # settings to phasma_settings.json while this lab ran. Compare parsed JSON with normalized
    # equivalent scene/project paths so the lab editor's own GUI::SaveEditorConfig() rewrite
    # (which turns startup_scene into "Assets/Scenes/...") is recognized and restored cleanly.
    external_conflict = False
    if settings_path.exists():
        current_bytes = settings_path.read_bytes()
        matches_backup = backup_path.exists() and (current_bytes == backup_path.read_bytes())
        matches_lab = (
            expected_bytes is not None
            and settings_match_expected(current_bytes, expected_bytes, base_dir)
        )
        external_conflict = not (matches_lab or matches_backup)

    if external_conflict:
        if backup_path.exists():
            preserved_backup = unique_preserved_path(settings_path)
            atomic_copy_file(backup_path, preserved_backup)
            backup_path.unlink(missing_ok=True)
            expected_path.unlink(missing_ok=True)
            print(
                f"[Lab] WARNING: {settings_path.name} was modified externally while the lab ran; "
                f"preserving the live file and keeping your pre-lab backup at {preserved_backup.name}.",
                file=sys.stderr,
            )
        else:
            absent_marker.unlink(missing_ok=True)
            expected_path.unlink(missing_ok=True)
            print(
                f"[Lab] WARNING: {settings_path.name} was created/modified externally while the lab ran; "
                f"preserving the live file instead of deleting it.",
                file=sys.stderr,
            )
        return

    if backup_path.exists():
        atomic_copy_file(backup_path, settings_path)
        backup_path.unlink(missing_ok=True)
        expected_path.unlink(missing_ok=True)
        print(f"[Lab] Restored original {settings_path.name} from on-disk backup.")
    elif absent_marker.exists():
        settings_path.unlink(missing_ok=True)
        absent_marker.unlink(missing_ok=True)
        expected_path.unlink(missing_ok=True)
        print(f"[Lab] Removed temporary {settings_path.name} (was absent before launch).")


def restore_editor_config_backup(
    editor_config_path: Path,
    ed_backup_path: Path,
    ed_absent_marker: Path,
    ed_expected_scene_path: Path,
) -> None:
    if not ed_backup_path.exists() and not ed_absent_marker.exists():
        ed_expected_scene_path.unlink(missing_ok=True)
        return

    expected_norm_scene = (
        ed_expected_scene_path.read_text(encoding="utf-8").strip()
        if ed_expected_scene_path.exists()
        else ""
    )

    external_conflict = False
    if editor_config_path.exists():
        current_bytes = editor_config_path.read_bytes()
        if ed_backup_path.exists():
            backup_bytes = ed_backup_path.read_bytes()
            if current_bytes != backup_bytes:
                try:
                    cur = json.loads(current_bytes.decode("utf-8"))
                    bak = json.loads(backup_bytes.decode("utf-8"))
                    if isinstance(cur, dict) and isinstance(bak, dict) and expected_norm_scene:
                        cur_rest = {k: v for k, v in cur.items() if k != "last_scene"}
                        bak_rest = {k: v for k, v in bak.items() if k != "last_scene"}
                        cur_scene = normalize_path_value(cur.get("last_scene", ""), LAB_ROOT)
                        external_conflict = not (cur_rest == bak_rest and cur_scene == expected_norm_scene)
                    else:
                        external_conflict = True
                except Exception:
                    external_conflict = True
        else:
            # File was absent before launch: safe to delete only if it contains solely lab's last_scene
            try:
                cur = json.loads(current_bytes.decode("utf-8"))
                cur_scene = normalize_path_value(cur.get("last_scene", ""), LAB_ROOT) if isinstance(cur, dict) else ""
                is_only_lab_scene = (
                    isinstance(cur, dict)
                    and set(cur.keys()) == {"last_scene"}
                    and bool(expected_norm_scene)
                    and cur_scene == expected_norm_scene
                )
                external_conflict = not is_only_lab_scene
            except Exception:
                external_conflict = True

    if external_conflict:
        if ed_backup_path.exists():
            preserved_backup = unique_preserved_path(editor_config_path)
            preserved_backup.parent.mkdir(parents=True, exist_ok=True)
            atomic_copy_file(ed_backup_path, preserved_backup)
            ed_backup_path.unlink(missing_ok=True)
            ed_expected_scene_path.unlink(missing_ok=True)
            print(
                f"[Lab] WARNING: {editor_config_path.name} was modified externally while the lab ran; "
                f"preserving the live file and keeping your pre-lab backup at {preserved_backup.name}.",
                file=sys.stderr,
            )
        else:
            ed_absent_marker.unlink(missing_ok=True)
            ed_expected_scene_path.unlink(missing_ok=True)
            print(
                f"[Lab] WARNING: {editor_config_path.name} was created/modified externally while the lab ran; "
                f"preserving the live file instead of deleting it.",
                file=sys.stderr,
            )
        return

    if ed_backup_path.exists():
        editor_config_path.parent.mkdir(parents=True, exist_ok=True)
        atomic_copy_file(ed_backup_path, editor_config_path)
        ed_backup_path.unlink(missing_ok=True)
        ed_expected_scene_path.unlink(missing_ok=True)
        print(f"[Lab] Restored original {editor_config_path.name} from on-disk backup.")
    elif ed_absent_marker.exists():
        editor_config_path.unlink(missing_ok=True)
        ed_absent_marker.unlink(missing_ok=True)
        ed_expected_scene_path.unlink(missing_ok=True)
        print(f"[Lab] Removed temporary {editor_config_path.name} (was absent before launch).")


def main() -> int:
    parser = argparse.ArgumentParser(description="Run a PhasmaEngine rendering refresher scene lab.")
    parser.add_argument("scene", help="Scene name (e.g. 01_rendergraph_ok, 02_shadow_bias_fault, 03_pipeline_overlay_fault)")
    parser.add_argument("--api", default="vulkan", choices=["vulkan", "dx12"], help="Graphics API backend")
    parser.add_argument("--app", default="editor", choices=["editor", "player"], help="Launch in PhasmaEditor or PhasmaPlayer")
    parser.add_argument("--build-dir", default=os.environ.get("PE_BUILD_DIR", "build-ninja"), help="Build directory relative to repo root")
    parser.add_argument("--config", default=os.environ.get("PE_BUILD_CONFIG", "Release"), help="Build config (Release/Debug)")
    parser.add_argument("--shader-compiler", default="dxc", choices=["dxc", "slang"], help="Shader compiler backend")
    # Unknown arguments are forwarded to the engine executable (e.g. --display 1).
    args, engine_args = parser.parse_known_args()

    scene_name = args.scene if args.scene.endswith(".pescene") else f"{args.scene}.pescene"
    scene_path = SCENES_DIR / scene_name
    if not scene_path.exists():
        avail = sorted(p.stem for p in SCENES_DIR.glob("*.pescene"))
        print(f"Scene not found: {scene_path}\nAvailable labs: {', '.join(avail)}", file=sys.stderr)
        return 1

    build_dir = (ENGINE_ROOT / args.build_dir).resolve()
    exe = find_exe(build_dir, args.config, args.app)
    bin_dir = exe.parent
    settings_path = bin_dir / "phasma_settings.json"
    backup_path = bin_dir / "phasma_settings.json.lab_backup"
    absent_marker = bin_dir / "phasma_settings.json.lab_absent"
    expected_path = bin_dir / "phasma_settings.json.lab_expected"
    editor_config_path = bin_dir / "Assets" / "editor_config.json"
    ed_backup_path = bin_dir / ".editor_config.json.lab_backup"
    ed_absent_marker = bin_dir / ".editor_config.json.lab_absent"
    ed_expected_scene_path = bin_dir / ".editor_config.json.lab_expected_scene"
    lock_path = bin_dir / ".run_scene_lab.lock"
    log_path = bin_dir / "PhasmaEngine.log"
    manifest_path = LAB_ROOT / "phasma_project.json"

    try:
        lock_fd = acquire_lock(lock_path)
    except RuntimeError as exc:
        print(f"[Lab] ERROR: {exc}", file=sys.stderr)
        return 2

    created_settings_backup = False
    created_editor_backup = False
    lab_settings_text = json.dumps(
        {
            "project_path": LAB_ROOT.as_posix(),
            "project_manifest": manifest_path.as_posix(),
            "startup_scene": scene_path.as_posix(),
            "audio_muted": True,
        },
        indent=2,
    )
    expected_norm_scene = normalize_path_value(scene_path.as_posix(), LAB_ROOT)
    try:
        # Clean up any abandoned .tmp artifacts from an interrupted backup step
        for p in (backup_path, absent_marker, expected_path, ed_backup_path, ed_absent_marker, ed_expected_scene_path):
            p.with_name(p.name + ".tmp").unlink(missing_ok=True)

        # If a previous run was force-killed after committing backups, recover them first using
        # the exact same persisted expected-state comparison. If recovery fails, preserve them!
        if backup_path.exists() or absent_marker.exists():
            print("[Lab] Recovering persisted phasma_settings.json backup from a previously interrupted lab run...")
            restore_from_disk_backup(settings_path, backup_path, absent_marker, expected_path)
        if ed_backup_path.exists() or ed_absent_marker.exists():
            print("[Lab] Recovering persisted editor_config.json backup from a previously interrupted lab run...")
            restore_editor_config_backup(editor_config_path, ed_backup_path, ed_absent_marker, ed_expected_scene_path)

        # Atomically commit backups + expected state BEFORE modifying phasma_settings.json or launching!
        atomic_write_text(expected_path, lab_settings_text, encoding="utf-8")
        if settings_path.exists():
            atomic_copy_file(settings_path, backup_path)
        else:
            atomic_write_text(absent_marker, "absent\n", encoding="ascii")
        created_settings_backup = True

        atomic_write_text(ed_expected_scene_path, expected_norm_scene + "\n", encoding="utf-8")
        if editor_config_path.exists():
            atomic_copy_file(editor_config_path, ed_backup_path)
        else:
            atomic_write_text(ed_absent_marker, "absent\n", encoding="ascii")
        created_editor_backup = True

        atomic_write_text(settings_path, lab_settings_text, encoding="utf-8")

        cmd = [str(exe), "--api", args.api, "--shader-compiler", args.shader_compiler, *engine_args]
        print(f"[Lab] Launching: {' '.join(cmd)}")
        print(f"[Lab] Scene:     {scene_path}")
        print(f"[Lab] Log file:  {log_path}")
        proc = subprocess.run(cmd, cwd=str(bin_dir))
        if log_path.exists():
            lines = [
                ln for ln in log_path.read_text(encoding="utf-8", errors="replace").splitlines()
                if any(k in ln for k in ("[RenderGraph]", "[Pipeline]", "[RefresherLab]", "[Descriptor]", "WARN", "ERROR"))
            ]
            if lines:
                print("\n--- Relevant PhasmaEngine.log Diagnostics ---")
                for ln in lines[-25:]:
                    print(" ", ln)
        return proc.returncode
    finally:
        try:
            # Restore each file independently once this run committed its backup.
            # Never touch pre-existing recovery files if initial crash-recovery failed.
            try:
                if created_settings_backup:
                    restore_from_disk_backup(settings_path, backup_path, absent_marker, expected_path)
            finally:
                if created_editor_backup:
                    restore_editor_config_backup(
                        editor_config_path, ed_backup_path, ed_absent_marker, ed_expected_scene_path
                    )
        finally:
            release_lock(lock_fd, lock_path)


if __name__ == "__main__":
    sys.exit(main())
