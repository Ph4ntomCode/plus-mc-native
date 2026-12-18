"""Standalone native module builds for the live ABI acceptance tests.

The fixture shares no CMake target or engine libraries with the host. Auxiliary
MSVC outputs stay next to the module inside the test's temporary directory.
"""
import subprocess
import sys
from pathlib import Path


def module_suffix(system=None):
    system = sys.platform if system is None else system
    return '.dll' if system == 'win32' else '.dylib' if system == 'darwin' else '.so'


def msvc_driver(compiler):
    return Path(compiler).name.lower() in ('cl', 'cl.exe', 'clang-cl', 'clang-cl.exe')


def compile_command(compiler, source, include_dir, module, language='c++', system=None):
    """Return a driver command; never use a shell or infer language from suffix."""
    if language not in ('c', 'c++'):
        raise ValueError('native fixture language must be c or c++')
    compiler, source, include_dir, module = map(Path, (compiler, source, include_dir, module))
    system = sys.platform if system is None else system
    if msvc_driver(compiler):
        language_flags = ['/std:c11', '/TC'] if language == 'c' else ['/std:c++20', '/TP', '/EHsc']
        return ([str(compiler), '/nologo', '/W4', '/MD', '/LD'] + language_flags +
                ['/I' + include_dir.as_posix(), source.as_posix(),
                 '/Fo' + module.with_suffix('.obj').as_posix(),
                 '/Fe' + module.as_posix(), '/link',
                 '/IMPLIB:' + module.with_suffix('.lib').as_posix()])
    command = [str(compiler), '-std=c11' if language == 'c' else '-std=c++20',
               '-Wall', '-Wextra', '-I', str(include_dir), str(source)]
    command += ['-dynamiclib'] if system == 'darwin' else ['-shared']
    if system not in ('darwin', 'win32'):
        command += ['-fPIC']
    return command + ['-o', str(module)]


def compile_module(compiler, source, include_dir, module, language='c++'):
    command = compile_command(compiler, source, include_dir, module, language)
    result = subprocess.run(command, cwd=Path(module).parent, capture_output=True,
                            text=True, timeout=120)
    if result.returncode:
        raise RuntimeError(f'native fixture compile failed ({result.returncode}): '
                           f'{command!r}\n{result.stdout}{result.stderr}')
    if not Path(module).is_file():
        raise RuntimeError(f'native compiler did not produce {module}: {result.stdout}{result.stderr}')
    return command


def compiler_version(compiler):
    command = [str(compiler)]
    if Path(compiler).name.lower() not in ('cl', 'cl.exe'):
        command.append('--version')
    result = subprocess.run(command, capture_output=True, text=True, timeout=30)
    # cl writes its version to stderr and returns nonzero when no source is supplied.
    lines = (result.stdout + result.stderr).splitlines()
    if not lines:
        raise RuntimeError(f'compiler returned no version identity: {command!r}')
    return lines[:2]
