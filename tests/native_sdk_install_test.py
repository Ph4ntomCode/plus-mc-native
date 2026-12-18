#!/usr/bin/env python3
"""Install the header-only SDK, build its exported template, run the module."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import plugin_test


def checked(arguments):
    result = subprocess.run(list(map(str, arguments)), capture_output=True, text=True, timeout=180)
    if result.returncode:
        raise AssertionError(f'{arguments!r} failed:\n{result.stdout}{result.stderr}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('server', type=Path)
    parser.add_argument('data', type=Path)
    parser.add_argument('c_compiler')
    parser.add_argument('cxx_compiler')
    parser.add_argument('cmake')
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    if not plugin_test.wire_client.require_vanilla_data(args.data.resolve()):
        return 77
    with tempfile.TemporaryDirectory(prefix='plusmc-sdk-install-') as temporary:
        root = Path(temporary)
        prefix = root / 'sdk'
        checked([args.cmake, '-S', repo / 'sdk', '-B', root / 'sdk-build',
                 f'-DCMAKE_C_COMPILER={args.c_compiler}', f'-DCMAKE_CXX_COMPILER={args.cxx_compiler}',
                 f'-DCMAKE_INSTALL_PREFIX={prefix}', '-DCMAKE_INSTALL_LIBDIR=lib'])
        checked([args.cmake, '--install', root / 'sdk-build', '--config', 'Release'])
        assert (prefix / 'share/licenses/plusmc/LICENSE.PLUGIN-API').is_file(), 'SDK license missing'
        source = root / 'standalone-mod'
        shutil.copytree(prefix / 'share/plusmc/template', source)
        checked([args.cmake, '-S', source, '-B', root / 'mod-build',
                 f'-DCMAKE_CXX_COMPILER={args.cxx_compiler}', f'-DCMAKE_PREFIX_PATH={prefix}',
                 f'-DCMAKE_INSTALL_PREFIX={root / "plugins"}'])
        checked([args.cmake, '--build', root / 'mod-build', '--config', 'Release'])
        checked([args.cmake, '--install', root / 'mod-build', '--config', 'Release'])
        mod = root / 'plugins/native-hello'
        assert (mod / '+mc-plugin.toml').is_file(), 'installed manifest missing'
        assert any(p.suffix in ('.so', '.dylib', '.dll') for p in mod.iterdir()), 'installed module missing'
        config = root / 'config'
        config.mkdir()
        (config / 'eula.txt').write_text('eula=true\n')
        log = root / 'server.log'
        process = bot = None
        try:
            process, port = plugin_test.start(str(args.server.resolve()), str(args.data.resolve()),
                ['--plugins', str(root / 'plugins'), '--config-dir', str(config), '--accept-eula'],
                str(log), {'PLUSMC_DAY_CYCLE': '0', 'PLUSMC_AUTOSAVE_SECS': '0'})
            bot = plugin_test.Bot('NativeSdkBot', port)
            bot.join()
            plugin_test.wait_for_chat(bot, lambda line: 'Hello from a native mod' in line,
                                      command='/nativehello', what='installed SDK template reply')
            plugin_test.wait_for_log(str(log), 'native SDK join: NativeSdkBot')
            plugin_test.wait_for_log(str(log), 'native SDK scheduled tick')
            bot.close()
            bot = None
            code, content = plugin_test.stop(process, str(log))
            process = None
            assert code == 0, content[-4000:]
            assert 'native SDK template loaded' in content and 'native SDK template disabled' in content, content[-4000:]
            print('PASS installed SDK template: independent CMake build, command, event, scheduled task, shutdown')
        finally:
            if bot is not None:
                bot.close()
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)


if __name__ == '__main__':
    sys.exit(main())
