"""Run the actual editor on the two-card scene, then compare against Blender Cycles."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
CARGO_RUNNER = HERE.parents[1] / 'editor/plugins/rust_cargo.py'
PROJ = """config_version=5
[application]
config/name="Cycles M8 QA"
"""
MANIFEST = """[package]
name = "godot_game"
version = "0.1.0"
edition = "2024"
publish = false

[lib]
crate-type = ["cdylib", "rlib"]

[dependencies]
godot = { version = "=0.5.6", features = ["api-custom-json"%s] }

[profile.dev]
debug = 0

[workspace]
"""
CARGO_CONFIG = """[build]
target-dir = "../.godot/rust/target"

[env]
GDRUST_GODOT_API_JSON = { value = "../.godot/rust/extension_api.json", relative = true }
GDRUST_GODOT_INTERFACE_JSON = { value = "../.godot/rust/gdextension_interface.json", relative = true }
"""
EXTENSION = """; Managed by Godot Rust
[configuration]
entry_symbol = "gdext_rust_init"
compatibility_minimum = "4.8"
reloadable = true

[libraries]
%s = "res://rust_bin/%s"
"""


def build_probe(editor, project, env):
    # Generate both binding inputs from the editor under test, not a stock Godot release.
    api = project / '.godot/rust'
    api.mkdir(parents=True)
    subprocess.run([editor, '--headless', '--dump-extension-api', '--dump-gdextension-interface-json'],
                   cwd=api, env=env, check=True, timeout=120)
    with (api / 'extension_api.json').open(encoding='utf-8') as file:
        precision = json.load(file)['header']['precision']
    crate = project / 'rust'
    (crate / 'src').mkdir(parents=True)
    (crate / '.cargo').mkdir()
    (crate / '.gdignore').write_bytes(b'# Godot Rust project v1\n')
    (crate / '.cargo/config.toml').write_text(CARGO_CONFIG)
    (crate / 'Cargo.toml').write_text(MANIFEST % (', "double-precision"' if precision == 'double' else ''))
    shutil.copy2(HERE / 'image_regression.rs', crate / 'src/lib.rs')

    # Use the same toolchain selection, dependency fetch and offline build as the editor.
    build = subprocess.run([sys.executable, '-I', CARGO_RUNNER, project, 'build'], env=env,
                           stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, check=True, timeout=510)
    result = json.loads(build.stdout)
    if not result['ok']:
        raise RuntimeError(result['output'] or result['error'])
    artifact = project / result['artifact'].removeprefix('res://')
    platform = {'.dll': 'windows', '.dylib': 'macos', '.so': 'linux'}[artifact.suffix]
    library = f'{artifact.stem}_{os.getpid()}_{time.monotonic_ns()}{artifact.suffix}'
    (project / 'rust_bin').mkdir()
    shutil.copy2(artifact, project / 'rust_bin' / library)
    (project / 'rust_game.gdextension').write_bytes((EXTENSION % (platform, library)).encode())
    # Register before the first editor launch so the native EditorPlugin runs on startup.
    (project / '.godot/extension_list.cfg').write_bytes(b'res://rust_game.gdextension\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('editor', type=Path, help='standalone Godot editor executable')
    parser.add_argument('server', type=Path)
    parser.add_argument('blender', type=Path)
    parser.add_argument('--gpu', choices=('metal', 'cuda', 'optix'), default='metal')
    args = parser.parse_args()
    gpu = {'metal': 2, 'cuda': 3, 'optix': 4}[args.gpu]
    with tempfile.TemporaryDirectory() as work:
        root = Path(work).resolve()
        project = root / 'project'
        editor = root / args.editor.name
        shutil.copy2(args.editor, editor)
        (root / '_sc_').touch()
        env = dict(os.environ, GCRS_SERVER=str(args.server.resolve()), GCRS_GPU=str(gpu),
                   GCRS_RESULTS=root.as_posix(), APPDATA=str(root), LOCALAPPDATA=str(root))
        build_probe(editor, project, env)
        (project / 'project.godot').write_text(PROJ)
        shutil.copy2(HERE / 'm3_cards.tscn', project)
        # The standalone Windows editor has no console. Preserve probe errors before cleanup.
        log = root / 'editor.log'
        try:
            subprocess.run([editor, '--editor', '--single-window', '--path', project, '--log-file', log],
                           env=env, check=True, timeout=120)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            if log.is_file():
                print(log.read_text(encoding='utf-8', errors='replace'), file=sys.stderr)
            raise
        subprocess.run([args.blender, '-b', '--factory-startup', '--python-exit-code', '1',
                        '-P', HERE / 'compare_m3.py', '--', root / 'device_1.exr',
                        root / f'device_{gpu}.exr'], check=True, timeout=120)


if __name__ == '__main__':
    main()
