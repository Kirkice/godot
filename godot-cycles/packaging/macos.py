#!/usr/bin/env python3
"""Package a completed build.sh build. No install step, downloads or Blender.app.

python3 packaging/macos.py           # local development archive
python3 packaging/macos.py --public  # distribution gate (nonzero while blocked)
"""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tarfile
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD_DIR', ROOT.parents[1] / 'build_cycles_release')).resolve()
BLENDER = Path(os.environ.get('BLENDER_SOURCE', ROOT.parents[1] / 'blender')).resolve()
LIBS = BLENDER / 'lib/macos_arm64'
CYCLES = BLENDER / 'intern/cycles'
SERVER = 'bin/godot-cycles-server'
NAME = 'godot-cycles-macos-arm64-local'
SYSTEM = ('/usr/lib/', '/System/Library/')


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def output(*args):
    return subprocess.check_output(args, cwd=BUILD, text=True)


def build_inputs():
    cache = dict(re.findall(r'^([^:/#\n]+):\w+=(.*)$', (BUILD / 'CMakeCache.txt').read_text(), re.M))
    for key, expected in {'CMAKE_HOME_DIRECTORY': str(BLENDER), 'CMAKE_BUILD_TYPE': 'Release',
                          'WITH_BLENDER': 'OFF', 'WITH_CYCLES_BLENDER': 'OFF',
                          'WITH_CYCLES_DEVICE_METAL': 'ON', 'WITH_CYCLES_OSL': 'OFF'}.items():
        if cache.get(key) != expected:
            raise SystemExit(f'Expected {key}={expected}; use build.sh first')

    # Only query Ninja metadata. Include all members of linked archives conservatively:
    # a link input is not proof that a particular symbol survived dead stripping.
    ninja = cache['CMAKE_MAKE_PROGRAM']
    link = shlex.split(output(ninja, '-t', 'commands', '-s', SERVER))
    archives = sorted({arg for arg in link if arg.endswith('.a')})
    local = [arg for arg in archives if not Path(arg).is_absolute()]
    if not local:
        raise SystemExit('Missing Cycles link inputs')
    members = shlex.split(output(ninja, '-t', 'commands', '-s', *local))
    objects = sorted({arg for arg in link + members if arg.endswith('.o')})
    deps = output(ninja, '-t', 'deps', *objects)
    if not objects or deps.count('(VALID)') != len(objects):
        raise SystemExit('Incomplete or stale Ninja dependency records; rebuild first')
    paths = {(BUILD / line.strip()).resolve() for line in set(deps.splitlines()) if line.startswith('    ')}
    sources = {p for p in paths if ROOT in p.parents or (BLENDER in p.parents and LIBS not in p.parents)}
    headers = {p.relative_to(LIBS).parts[0] for p in paths if LIBS in p.parents}
    static = {}
    for arg in archives:
        path = BUILD / arg
        package = None
        if arg not in local:
            package = path.relative_to(LIBS).parts[0]
            if path.name == 'libblosc.a':  # installed under openvdb/lib
                package = 'blosc'
        key = arg if not package else str(path.relative_to(BLENDER))
        static[key] = {'sha256': digest(path), 'package': package}
    return sources, headers, static


def kernels():
    # CMake's delayed_install list is the runtime data manifest, unlike the
    # development bin/source symlink which points at the entire Cycles tree.
    install = (BUILD / 'intern/cycles/cmake_install.cmake').read_text()
    files = set()
    for name in re.findall(r'file\(INSTALL DESTINATION "[^"]+/source/(?:util|kernel)[^"]*" '
                           r'TYPE FILE [^\n]*FILES "([^"]+)"\)', install):
        path = Path(name).resolve(strict=True)
        rel = path.relative_to(CYCLES)
        if rel.parts[:2] == ('kernel', 'device') and rel.parts[2] not in ('gpu', 'metal'):
            continue
        if rel.parts[0] not in ('kernel', 'util') or path.suffix not in ('.h', '.metal'):
            raise SystemExit(f'Unexpected runtime file: {path}')
        files.add(path)
    for required in ('kernel/device/metal/kernel.metal', 'kernel/device/gpu/kernel.h', 'util/defines.h'):
        if CYCLES / required not in files:
            raise SystemExit(f'Missing Cycles runtime data: {required}')
    return files


def macho(path):
    info = output('/usr/bin/otool', '-hv', '-l', path)
    if re.findall(r'^MH_MAGIC_64\s+(\w+)', info, re.M) != ['ARM64']:
        raise SystemExit(f'Expected thin arm64 Mach-O: {path}')
    result = {'loads': [], 'rpaths': [], 'id': None}
    for cmd, value in re.findall(r'\bcmd (LC_\w+)\n\s*cmdsize \d+\n\s*(?:path|name) (.*?) \(offset \d+\)', info):
        if cmd == 'LC_RPATH':
            result['rpaths'].append(value)
        elif cmd == 'LC_ID_DYLIB':
            result['id'] = value
        elif cmd.endswith('_DYLIB'):
            result['loads'].append(value)
    if not result['loads']:
        raise SystemExit(f'No Mach-O dependencies found: {path}')
    return result


def stage_binaries(stage):
    pending = {SERVER: BUILD / SERVER}
    binaries = {}
    while pending:
        dest, src = pending.popitem()
        path = stage / dest
        path.parent.mkdir(exist_ok=True)
        shutil.copyfile(src, path)
        path.chmod(0o755)
        info = macho(path)
        changes = []
        runpath = '@executable_path/../lib' if dest == SERVER else '@loader_path'
        for entry in info['rpaths']:
            if entry != runpath:
                changes.extend(['-delete_rpath', entry])
        if runpath not in info['rpaths']:
            changes.extend(['-add_rpath', runpath])
        identity = None if dest == SERVER else '@rpath/' + src.name
        if identity and info['id'] != identity:
            changes.extend(['-id', identity])
        loads = []
        for load in info['loads']:
            if load.startswith(SYSTEM):
                loads.append(load)
                continue
            name = Path(load).name
            candidates = list(LIBS.glob('*/lib/' + name))
            if len(candidates) != 1 or not name.endswith('.dylib'):
                raise SystemExit(f'{dest}: unresolved or ambiguous dependency {load}')
            lib = candidates[0]
            if LIBS not in lib.resolve().parents or (load.startswith('/') and Path(load).resolve() != lib.resolve()):
                raise SystemExit(f'{dest}: dependency outside Blender prebuilt libraries: {load}')
            if 'lib/' + name not in binaries:
                pending['lib/' + name] = lib
            new = '@rpath/' + name
            if load != new:
                changes.extend(['-change', load, new])
            loads.append(new)
        # OIDN loads these siblings at runtime; neither is an LC_LOAD_DYLIB.
        modules = []
        if src.name == 'libOpenImageDenoise.dylib':
            for device in ('cpu', 'metal'):
                plugin = f'libOpenImageDenoise_device_{device}.dylib'
                modules.append(plugin)
                if 'lib/' + plugin not in binaries:
                    pending['lib/' + plugin] = src.with_name(plugin)
        if changes:
            subprocess.run(['/usr/bin/install_name_tool', *changes, path], check=True)
            info = macho(path)
        if info != {'loads': loads, 'rpaths': [runpath], 'id': identity}:
            raise SystemExit(f'Unexpected relocated load commands: {path}')
        if dest != SERVER:
            info['origin'] = str(src.relative_to(BLENDER))
            info['package'] = src.relative_to(LIBS).parts[0]
        if modules:
            info['runtime_modules'] = modules
        binaries[dest] = info
    for dest in sorted(binaries, key=lambda name: name == SERVER):
        path = stage / dest
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', path], check=True)
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', path], check=True)
    return binaries


def library_notices(packages, blockers):
    # Match the prebuilt version table against Blender's generated license
    # catalog. Do not present unrelated Blender application licenses as ours.
    versions = dict(re.findall(r'^\| `([^`]+)` \| `([^`]+)`', (LIBS / 'deps.md').read_text(), re.M))
    catalog = {}
    license_id = None
    for line in (BLENDER / 'release/license/license.md').read_text().splitlines():
        if line.startswith('## '):
            match = re.search(r'/([^/]+)\.(?:html|txt)\)$', line)
            license_id = match.group(1) if match else None
        row = re.fullmatch(r'\| \[([^]]+)\]\((.*?)\) \| (.*?) \| `(.*)` \|', line)
        if row and license_id:
            name, url, version, copyright_text = row.groups()
            catalog[name.lower().replace(' ', '')] = dict(license=license_id, url=url,
                                                        version=version, copyright=copyright_text)
    libraries = {}
    for package in sorted(packages):
        entry = catalog.get('onetbb' if package == 'tbb' else package, {}).copy()
        version = versions.get('OIDN' if package == 'openimagedenoise' else package.upper())
        if not entry or not version or not (entry['version'] == version or
                (len(version) == 40 and version.startswith(entry['version']))):
            blockers.append(f'{package}: missing or inconsistent prebuilt version/attribution')
        entry['prebuilt_version'] = version
        libraries[package] = entry
    return libraries


def audit(stage, binaries, files):
    inputs, headers, static = build_inputs()
    packages = headers | {x['package'] for x in static.values() if x['package']}
    packages.update(x['package'] for x in binaries.values() if 'package' in x)
    blockers = [
        'Ad hoc signatures only: no Developer ID, hardened runtime or notarization.',
        'Verify upstream LICENSE/NOTICE completeness and embedded third-party code in prebuilts, including OIDN weights and Metal device code.',
        'Review source changes, Metal SDK terms and corresponding-source obligations before redistribution.',
    ]
    libraries = library_notices(packages, blockers)
    notice = ['LOCAL DEVELOPMENT ONLY — PUBLIC DISTRIBUTION BLOCKED',
              'Godot Cycles standalone server; no Blender application or Godot editor included.',
              'Packaging changes: relocated Mach-O load paths, ad hoc signatures; Metal sources copied verbatim.',
              'No external OCIO configuration, CUDA SDK or precompiled Cycles GPU kernels bundled.',
              'Attributions from Blender release/license/license.md; see audit.json for input paths and coverage.', '']
    licenses = set()
    for name, entry in libraries.items():
        if 'license' in entry:
            licenses.add(entry['license'])
            notice.append(f"{name} {entry['version']} ({entry['license']}) {entry['url']}\n{entry['copyright']}")
    sources = {}
    credits = set()
    for path in sorted(inputs | files):
        base = ROOT if ROOT in path.parents else BLENDER
        name = base.name + '/' + str(path.relative_to(base))
        text = path.read_text(errors='replace')
        ids = sorted(set(re.findall(r'SPDX-License-Identifier:\s*([^*\r\n]+?)\s*(?:\*/|$)', text, re.M)))
        credits.update(re.findall(r'SPDX-FileCopyrightText:[ \t]*([^*\r\n]+)', text))
        licenses.update(ids)
        sources[name] = {'licenses': ids, 'compiled_input': path in inputs, 'metal_resource': path in files}
    for base in (ROOT, BLENDER):
        missing = sum(not v['licenses'] for k, v in sources.items() if k.startswith(base.name + '/'))
        if missing:
            blockers.append(f'{base.name}: {missing} source inputs without SPDX license identifiers; establish redistribution rights.')
    if any('GPL-' in item for item in licenses):
        blockers.append('GPL-family build inputs detected. Review guardedalloc, profile and blenlib usage, linked members, compatibility and source obligations; do not assume Apache-only.')
    if 'MPL-2.0' in licenses:
        blockers.append('Review MPL-covered files and provide required source availability notices for OpenVDB.')
    (stage / 'licenses').mkdir()
    for item in sorted(licenses):
        folder = 'others' if item == 'TOST-1.0' else 'spdx'
        src = BLENDER / 'release/license' / folder / (item + '.txt')
        if src.name != item + '.txt' or not src.is_file():
            blockers.append(f'Missing license text: {item}')
            continue
        shutil.copyfile(src, stage / 'licenses' / src.name)
    notice.extend(['', 'Source copyright notices:', *sorted(credits), '', 'Release blockers:', *blockers])
    (stage / 'NOTICE').write_text('\n'.join(notice) + '\n')
    report = dict(public_distribution=False, blockers=blockers, binaries=binaries, static_link_inputs=static,
                  prebuilt_header_packages=sorted(headers), libraries=libraries, sources=sources,
                  scope='Ninja link inputs (all archive members, not proof of inclusion), compiler dependencies, '
                        'Metal install resources, Mach-O closure and OIDN runtime modules. System SDK excluded. '
                        'Prebuilt internals and upstream NOTICE obligations not independently verified.')
    (stage / 'audit.json').write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    return blockers


def archive(stage):
    paths = sorted(p for p in stage.rglob('*') if p.is_file())
    (stage / 'SHA256SUMS').write_text(''.join(f'{digest(p)}  {p.relative_to(stage)}\n' for p in paths))
    dest = stage.with_name(NAME + '.tar.gz')

    def normalize(info):
        info.mtime = info.uid = info.gid = 0
        info.uname = info.gname = ''
        info.mode = 0o755 if info.isdir() or info.mode & 0o111 else 0o644
        return info

    with gzip.GzipFile(str(dest), 'wb', compresslevel=6, mtime=0) as stream:
        with tarfile.open(fileobj=stream, mode='w|') as tar:
            tar.add(stage, arcname=NAME, filter=normalize)
    dest.with_name(dest.name + '.sha256').write_text(f'{digest(dest)}  {dest.name}\n')
    return dest


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--public', action='store_true', help='require distribution clearance instead of creating a local archive')
    args = parser.parse_args()
    dist = BUILD / 'dist'
    dist.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dist) as temp:
        stage = Path(temp) / NAME
        stage.mkdir()
        files = kernels()
        for src in files:
            path = stage / 'bin/source' / src.relative_to(CYCLES)
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, path)
        binaries = stage_binaries(stage)
        blockers = audit(stage, binaries, files)
        print('Public distribution blocked:', *blockers, sep='\n  ')
        if args.public:
            return 2
        bundle = archive(stage)
        previous = dist / NAME
        if previous.exists():
            previous.rename(Path(temp) / 'previous')
        stage.rename(previous)
        for path in (bundle, bundle.with_name(bundle.name + '.sha256')):
            path.replace(dist / path.name)
        print(previous / 'audit.json', dist / bundle.name, sep='\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
