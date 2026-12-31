"""Opt-in Windows x64 community runtime. Never run downloads or DLLs in the game."""

import hashlib
import os
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

import methods

FORWARDER = "973761621353b99bee3dc7d4bb27b117fef2644f"
DLSS = "9981c6350dc58c0ce21f024fd65e31e851c31689"
FORWARDER_HASH = "9ea3b2639aca66df04bac0f37cc119e0b8b2f0de9d4160e54577981ed2c5f4de"
DLSS_HASH = "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e"
MODEL_HASH = "6eb209e764f39872625debd6abaf45e2bb6322f6f270f781f70c059ae30b3927"
ARCHIVE_HASH = "1da35941894994eb087e017577829e492454e9bae3a6a9397027069ceb74955c"


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _verify(path: Path, expected: str) -> None:
    if _sha256(path) != expected:
        raise ValueError(f"Unexpected SHA-256 for {path}. Refusing to use this file.")


def _fetch(path: Path, url: str, expected: str, archive_hash: str = "") -> Path:
    if path.exists():
        _verify(path, expected)
        return path

    print(f"Downloading {url} ...")
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        staged = Path(tmp) / path.name
        download = Path(tmp) / "model.zip" if archive_hash else staged
        # Use the system TLS stack and ignore per-user curl configuration.
        subprocess.run(
            [
                Path(os.environ["SystemRoot"]) / "System32" / "curl.exe",
                "-q",
                "-fsSL",
                "--proto",
                "=https",
                "--max-time",
                "300",
                "--output",
                download,
                url,
            ],
            check=True,
        )
        if archive_hash:
            _verify(download, archive_hash)
            with zipfile.ZipFile(download) as archive, archive.open(path.name) as src, staged.open("wb") as dst:
                shutil.copyfileobj(src, dst, 1024 * 1024)
        _verify(staged, expected)
        staged.replace(path)
    return path


def build_runtime(target, source, env):
    header, dlaa, adapter, model = (Path(node.abspath) for node in target)
    cache = Path(os.environ["LOCALAPPDATA"]) / "Godot" / "build_deps" / "dlss_community"
    cache.mkdir(parents=True, exist_ok=True)
    forwarder = _fetch(
        cache / "dlssnr_forwarder.cpp",
        f"https://raw.githubusercontent.com/Dagherbou/OptiScaler_DLSSNR/{FORWARDER}/OptiScaler/dlssnr/forwarder/dlssnr_forwarder.cpp",
        FORWARDER_HASH,
    )
    dlss = _fetch(
        cache / dlaa.name,
        f"https://raw.githubusercontent.com/NVIDIA/DLSS/{DLSS}/lib/Windows_x86_64/rel/nvngx_dlss.dll",
        DLSS_HASH,
    )
    sf = _fetch(
        cache / model.name,
        "https://github.com/RankFTW/rhi-repo/releases/download/dlssnr-310.8.SF-v2/nvngx_dlssnr_310.8.SF-v2.zip",
        MODEL_HASH,
        ARCHIVE_HASH,
    )

    # Never replace an existing NVIDIA runtime with a different version.
    for path, digest in ((dlaa, DLSS_HASH), (model, MODEL_HASH)):
        if path.exists():
            _verify(path, digest)

    # Build separately from Godot. No upstream objects enter the engine link.
    with tempfile.TemporaryDirectory(dir=dlaa.parent) as tmp:
        built = Path(tmp) / adapter.name
        subprocess.run(
            [
                env.WhereIs(env.subst("$CXX")), "/nologo", "/std:c++17", "/O2", "/MD", "/LD", "/Brepro",
                f"/I{forwarder.parent}", source[0].abspath, "d3d12.lib", f"/Fe:{built}", "/link", "/Brepro",
            ],
            cwd=tmp,
            env=env["ENV"],
            check=True,
        )
        adapter_hash = _sha256(built)
        for src, dst in ((dlss, dlaa), (sf, model)):
            if not dst.exists():
                staged = Path(tmp) / dst.name
                shutil.copyfile(src, staged)
                staged.replace(dst)
        built.replace(adapter)

    # Pin the locally compiled binary in the engine, not a writable sidecar.
    with methods.generated_wrapper(str(header)) as out:
        out.write("namespace DLSSCommunity {\nstruct File { const char *path; const char *sha256; };\n")
        for name, path, digest in (("DLAA", dlaa, DLSS_HASH), ("ADAPTER", adapter, adapter_hash), ("MODEL", model, MODEL_HASH)):
            rel = path.relative_to(dlaa.parent).as_posix()
            out.write(f'inline constexpr File {name} = {{ "{rel}", "{digest}" }};\n')
        out.write("} // namespace DLSSCommunity\n")
