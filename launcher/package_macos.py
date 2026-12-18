#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a local ad hoc signed launcher app from a macOS Release build."""
import argparse
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile


HELPERS = ('plusmc-client', 'plusmc-launch')
NOTICES = ('LICENSE', 'ATTRIBUTION.md', 'NOTICE.md', 'assets/OFL.txt', 'LICENSE_SKIA')


def check_contents(contents, libraries, desktop=False):
    expected = {'Info.plist', 'Resources/AppIcon.icns', '_CodeSignature/CodeResources'}
    expected.update('MacOS/' + name for name in HELPERS)
    expected.update('Frameworks/' + name for name in libraries)
    if desktop:
        expected.add('MacOS/plusmc-home')
        expected.update('Resources/' + Path(name).name for name in NOTICES)
    else:
        expected.add('MacOS/plusmc-launcher')
    actual = set()
    for path in contents.rglob('*'):
        if path.is_symlink():
            raise ValueError(f'Unexpected link in application: {path}')
        if not path.is_dir():
            actual.add(path.relative_to(contents).as_posix())
    if actual != expected:
        raise ValueError(f'Unexpected application inventory: {sorted(actual ^ expected)}')


def dependencies(image):
    lines = subprocess.check_output(['otool', '-L', image], text=True).splitlines()
    # A dylib lists its own install name before its dependencies.
    for line in lines[2 if image.suffix == '.dylib' else 1:]:
        name = line.strip().split(' (compatibility version')[0]
        if not name.startswith(('/usr/lib/', '/System/Library/')):
            yield name


def bundle(build, output, desktop=None):
    if output.suffix != '.app' or output.exists() or output.is_symlink():
        raise SystemExit('Choose a new .app output path')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        app = Path(tmp) / output.name
        contents = app / 'Contents'
        binaries = contents / 'MacOS'
        libraries = contents / 'Frameworks'
        resources = contents / 'Resources'
        for folder in (binaries, libraries, resources):
            folder.mkdir(parents=True)
        entry = 'plusmc-home' if desktop else 'plusmc-launcher'
        info = dict(CFBundleExecutable=entry, CFBundleIconFile='AppIcon',
                    CFBundleIdentifier='dev.plusmc.launcher', CFBundlePackageType='APPL',
                    CFBundleName=app.stem, CFBundleDisplayName=app.stem, CFBundleVersion='1',
                    CFBundleShortVersionString='0.1.0', NSHighResolutionCapable=True,
                    NSPrincipalClass='NSApplication')
        if desktop:
            info['CFBundleURLTypes'] = [dict(CFBundleURLSchemes=['msauth.dev.plusmc.launcher'])]
        (contents / 'Info.plist').write_bytes(plistlib.dumps(info))
        shutil.copyfile(Path(__file__).with_name('AppIcon.icns'), resources / 'AppIcon.icns')
        for name in HELPERS:
            shutil.copy(build / name, binaries / name)
        shutil.copy(desktop or build / entry, binaries / entry)
        if desktop:
            for name in NOTICES:
                shutil.copyfile(Path(__file__).with_name('desktop') / name, resources / Path(name).name)
        pending = list(binaries.iterdir())
        sources = {}
        while pending:
            image = pending.pop()
            library = image.parent == libraries
            prefix = '@loader_path/' if library else '@executable_path/../Frameworks/'
            changes = ['-id', '@rpath/' + image.name] if library else []
            for original in dependencies(image):
                path = Path(original)
                if not path.is_absolute() or path.suffix != '.dylib':
                    raise ValueError(f'Expected an absolute dylib path, got {original}')
                if path.name not in sources:
                    sources[path.name] = path.resolve()
                    target = libraries / path.name
                    shutil.copyfile(path, target)
                    target.chmod(0o755)
                    pending.append(target)
                elif sources[path.name] != path.resolve():
                    raise ValueError(f'Conflicting library names for {original}')
                changes.extend(['-change', original, prefix + path.name])
            if changes:
                subprocess.run(['install_name_tool', *changes, image], check=True)
            for link in dependencies(image):
                if not link.startswith(prefix) or not (libraries / Path(link).name).is_file():
                    raise ValueError(f'Unresolved library {link} in {image}')
        helpers = [binaries / name for name in HELPERS]
        for image in [*libraries.iterdir(), *helpers, app]:
            subprocess.run(['codesign', '--force', '--sign', '-', image], check=True)
        subprocess.run(['codesign', '--verify', '--deep', '--strict', app], check=True)
        check_contents(contents, sources, bool(desktop))
        app.rename(output)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--desktop', type=Path, help='Path to the Freya plusmc-home executable')
    args = parser.parse_args()
    bundle(args.build.resolve(), args.output.absolute(), args.desktop)
