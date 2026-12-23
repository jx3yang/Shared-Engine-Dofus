#!/usr/bin/env python3
"""Compile la DLL drop-in autonome version.dll pour le moteur Unity partagé Dofus 3.

Le build utilise les sources du projet, Python 3 + pefile et les outils Visual Studio
(MSVC x64 et MSBuild avec le pack de ciblage .NET Framework 4.7.2).
Il ne modifie aucun fichier de l'installation Dofus : la DLL produite est placée dans
--out (par défaut dist/version.dll dans le projet).
"""
from __future__ import annotations

import argparse
from collections.abc import Callable
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import subprocess
import sys

PROJECT_DIR = Path(__file__).resolve().parents[1]


def _check_private_files(directory: Path) -> None:
    # The public checkout contains neither JSON nor even the profiles directory.
    # Older standalone symbol catalogues may coexist with a complete pair.
    def versions(prefix: str) -> set[str]:
        return {p.stem.removeprefix(prefix) for p in directory.glob(f"{prefix}*.json") if p.is_file()}

    profiles_found = versions("profile-")
    symbols_found = versions("symbols-")
    if profiles_found:
        missing = [f"symbols-{v}.json" for v in sorted(profiles_found - symbols_found)]
    elif symbols_found:
        missing = [f"profile-{v}.json" for v in sorted(symbols_found)]
    else:
        missing = ["profile-<version>.json", "symbols-<version>.json"]
    if missing:
        raise SystemExit(
            "Compilation interrompue. Fichiers privés manquants dans core/profiles/\n"
            + "\n".join(f"  - {name}" for name in missing)
            + "\nLe profil et le catalogue doivent avoir la même version. "
            "Ces fichiers ne sont pas distribués sur GitHub."
        )


# Report absent private inputs before optional dependencies or client discovery.
if __name__ == "__main__" and not {"-h", "--help"}.intersection(sys.argv[1:]):
    _check_private_files(PROJECT_DIR / "core/profiles")

if str(PROJECT_DIR) not in sys.path:
    sys.path.insert(0, str(PROJECT_DIR))

from scripts import patch_profiles as profiles
from scripts.artifact_publish import stage_artifact
from scripts.artifact_validation import verify_standalone_version_dll_exports
from scripts.core_build import CORE_DIR, CORE_SOURCES, core_source_sha256, verify_core_build, write_core_build_header
from scripts.profile_catalog import checked_profile, installed_assembly

STANDALONE_DIR = PROJECT_DIR / "standalone"
STANDALONE_SOURCES = (
    profiles.HOT_ATTACH_CLIENT_SOURCE,
    STANDALONE_DIR / "host/background_host.cpp",
    STANDALONE_DIR / "host/background_surface.cpp",
    STANDALONE_DIR / "launcher/neutral_zaap_stub.cpp",
    STANDALONE_DIR / "host/standalone_host.cpp",
    STANDALONE_DIR / "bootstrap/standalone_mem_patcher.cpp",
    STANDALONE_DIR / "bootstrap/standalone_version_proxy.cpp",
    STANDALONE_DIR / "diagnostics/crash_report.cpp",
    STANDALONE_DIR / "diagnostics/log_archive.cpp",
    STANDALONE_DIR / "diagnostics/sentry_guard.cpp",
    STANDALONE_DIR / "diagnostics/session_diagnostics.cpp",
    STANDALONE_DIR / "diagnostics/session_header.cpp",
    STANDALONE_DIR / "loading/startup_loading.cpp",
)


def vcvars64_path() -> Path:
    if os.name != "nt":
        raise RuntimeError("La compilation requiert Windows avec les outils C++ x64 Visual Studio.")
    pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(pf86) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if not vswhere.is_file():
        raise RuntimeError("vswhere.exe introuvable : installer Visual Studio / Build Tools C++ x64.")
    installation = subprocess.check_output(
        [
            str(vswhere),
            "-latest",
            "-products", "*",
            "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property", "installationPath",
        ],
        text=True,
    ).strip()
    path = Path(installation) / "VC/Auxiliary/Build/vcvars64.bat"
    if not installation or not path.is_file():
        raise RuntimeError("Outils C++ x64 Visual Studio introuvables (vcvars64.bat).")
    return path


def sha256_file(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


@contextmanager
def _lock_work_directory(build_dir: Path):
    import msvcrt

    build_dir.mkdir(parents=True, exist_ok=True)
    with (build_dir / "standalone-build.lock").open("a+b") as lock:
        lock.seek(0)
        try:
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise RuntimeError(f"Une compilation utilise déjà {build_dir}.") from error
        yield


def build_loading_resource(vcvars: Path, build_dir: Path) -> tuple[Path, Path]:
    msbuild = vcvars.parents[3] / "MSBuild/Current/Bin/amd64/MSBuild.exe"
    loading_dir = STANDALONE_DIR / "loading"
    project = loading_dir / "SharedLoading.csproj"
    output = build_dir / "loading"
    intermediate = build_dir / "loading-obj"
    subprocess.run(
        [str(msbuild), str(project), "/nologo", "/v:minimal", "/p:Configuration=Release",
         f"/p:OutputPath={output}{os.sep}", f"/p:IntermediateOutputPath={intermediate}{os.sep}"],
        cwd=build_dir, check=True, timeout=120,
    )
    executable = output / "SharedLoading.exe"
    header = loading_dir / "startup_loading_resource.h"
    script = build_dir / "startup-loading.rc"
    script.write_text(
        f'#pragma code_page(65001)\n#include "{header.as_posix()}"\n'
        f'SHARED_LOADING_RESOURCE RCDATA "{executable.as_posix()}"\n',
        encoding="utf-8",
    )
    return script, script.with_suffix(".res")


def build_standalone_dll(
    output_dir: Path,
    build_dir: Path,
    version: str,
    *,
    profile_build: bool = False,
    patch_descriptor: dict,
    inputs_sha256: tuple[bytes, bytes, bytes],
    additional_validation: Callable[[Path], None] | None = None,
) -> Path:
    """Build version.dll from the local core and standalone directories."""
    profiles.verify_appel_session_abi()
    vcvars = vcvars64_path()
    output_dir = output_dir.resolve()
    build_dir = build_dir.resolve()
    with _lock_work_directory(build_dir):
        generated = build_dir / "generated"
        profiles.generate_client_symbols_header(version, generated)
        profiles.generate_standalone_patch_header(patch_descriptor, version, inputs_sha256, generated)
        return _link_standalone(output_dir, build_dir, generated, vcvars, additional_validation, profile_build)


def _link_standalone(
    output_dir: Path,
    build_dir: Path,
    generated: Path,
    vcvars: Path,
    additional_validation: Callable[[Path], None] | None,
    profile_build: bool = False,
) -> Path:
    if CORE_DIR != PROJECT_DIR / "core" or any(
        not path.resolve().is_relative_to(PROJECT_DIR) for path in CORE_SOURCES + STANDALONE_SOURCES
    ):
        raise ValueError("La compilation autonome exige des sources contenues dans son projet.")
    output_dir.mkdir(parents=True, exist_ok=True)
    core_revision = write_core_build_header(generated)
    resource_script, loading_resource = build_loading_resource(vcvars, build_dir)

    sources = " ".join(f'"{src}"' for src in (CORE_SOURCES + STANDALONE_SOURCES))
    dll_out = output_dir / "version.dll"
    def_file = STANDALONE_DIR / "bootstrap/version_proxy.def"
    batch = build_dir / "compiler-standalone.cmd"
    profile_flag = "/DSHARED_PROFILE_BUILD " if profile_build else ""
    with stage_artifact(dll_out) as staged:
        commandes = (
            f'@echo off\ncall "{vcvars}" >nul\nif errorlevel 1 exit /b 1\n'
            f'rc /nologo /fo "{loading_resource}" "{resource_script}"\nif errorlevel 1 exit /b 1\n'
            f'cl /nologo /MP /Brepro /std:c++17 /O2 /W4 /WX /EHsc /MT /utf-8 /DUNICODE /D_UNICODE '
            f'/D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DNTDDI_VERSION=0x0A000002 '
            f'/DDOFUS_SHARED_ENGINE {profile_flag}/I"{generated}" /I"{CORE_DIR}" /I"{PROJECT_DIR}" /LD {sources} '
            f'"{loading_resource}" /Fo"{build_dir}\\\\" /Fe"{staged}" '
            f'/link /DEF:"{def_file}" /Brepro /DEBUG:NONE /NOCOFFGRPINFO /INCREMENTAL:NO '
            f'/DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /CETCOMPAT '
            f'/IMPLIB:"{build_dir / "version.lib"}" kernel32.lib user32.lib gdi32.lib advapi32.lib dwmapi.lib shell32.lib ws2_32.lib bcrypt.lib ole32.lib setupapi.lib cabinet.lib\n'
            'exit /b %errorlevel%\n'
        )
        batch.write_text(commandes, encoding="utf-8")
        subprocess.run(
            [os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", str(batch)],
            cwd=build_dir,
            env={key: value for key, value in os.environ.items() if key.upper() not in {"CL", "_CL_", "LINK", "_LINK_"}},
            check=True,
            timeout=180,
        )
        if core_source_sha256() != core_revision:
            raise RuntimeError("Les sources du cœur ont changé pendant la compilation.")
        verify_core_build(staged, core_revision)
        verify_standalone_version_dll_exports(staged)
        if additional_validation is not None:
            additional_validation(staged)
    return dll_out


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--assembly",
        type=Path,
        help="Chemin explicite vers GameAssembly.dll (par défaut : installation Ankama Launcher).",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=PROJECT_DIR / "dist",
        help="Dossier de sortie pour version.dll (par défaut : dist/).",
    )
    parser.add_argument(
        "--work",
        type=Path,
        default=PROJECT_DIR / "obj",
        help="Dossier temporaire pour les objets MSVC (.obj/.lib/.exp).",
    )
    parser.add_argument(
        "--profile", action="store_true",
        help="Activer les mesures locales par défaut, sans échantillonnage de pile.",
    )
    args = parser.parse_args()

    original = (args.assembly or installed_assembly()).resolve()
    source = original.read_bytes()
    profile, _ = checked_profile(original, source)
    version = profile["version"]
    if not profiles.has_shared_profile(version):
        parser.error(f"Version client non supportée pour le moteur partagé : {version}")

    unity_player = original.with_name("UnityPlayer.dll")
    if sha256_file(unity_player) != profile["unity_player_sha256"]:
        parser.error("UnityPlayer.dll ne correspond pas au moteur vérifié pour ce profil.")

    out_dir = args.out.resolve()
    if out_dir.is_relative_to(original.parent):
        parser.error("Compiler version.dll en dehors du dossier d'installation de Dofus.")

    scoped_table, options_table, iface_table, deroul_table = profiles.patch_tables(profile)

    descriptor = profiles.assemble_standalone_patch(
        source,
        profile["update_rva"],
        profiles.UPDATE_PROLOGUE,
        scoped_table,
        options_table,
        iface_table,
        cycle_visuel=True,
        nombre_vues=profiles.VUES_SECONDAIRES,
        deroulement_prologues=deroul_table,
    )
    inputs_sha256 = (
        hashlib.sha256(source).digest(),
        bytes.fromhex(profile["unity_player_sha256"]),
        bytes.fromhex(profile["metadata_sha256"]),
    )
    dll_path = build_standalone_dll(
        out_dir, args.work, version, profile_build=args.profile, patch_descriptor=descriptor, inputs_sha256=inputs_sha256,
    )
    print(
        f"version.dll autonome préparée pour Dofus {version} : {dll_path} "
        f"(sha256={sha256_file(dll_path)}, sites={len(descriptor['sites'])}, "
        f"fixups={len(descriptor['fixups'])}, unwind={len(descriptor['unwinds'])})"
    )


if __name__ == "__main__":
    main()
