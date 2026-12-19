#!/usr/bin/env python3
"""Execute one current-header binary on retained prior and current hosts."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import socket
import subprocess
import sys
import time


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def checked(arguments, **kwargs):
    result = subprocess.run(arguments, capture_output=True, text=True, timeout=120, **kwargs)
    if result.returncode:
        raise RuntimeError(f'{arguments}: {result.stdout}{result.stderr}')
    return result.stdout.strip()


def wait_ready(process, log):
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        content = log.read_text(errors='replace') if log.exists() else ''
        match = re.search(r'listening on .*:(\d+)', content)
        if match:
            port = int(match.group(1))
            try:
                with socket.create_connection(('127.0.0.1', port), timeout=1):
                    return port
            except OSError:
                pass
        if process.poll() is not None:
            raise AssertionError(f'host exited before ready: {content[-4000:]}')
        time.sleep(0.05)
    raise AssertionError(f'host readiness timed out: {content[-4000:]}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--repo', type=Path, required=True)
    parser.add_argument('--prior-checkout', type=Path, required=True)
    parser.add_argument('--prior-server', type=Path, required=True)
    parser.add_argument('--current-server', type=Path, required=True)
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    repo = args.repo.resolve()
    prior = args.prior_checkout.resolve()
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=True)
    sys.path.insert(0, str(repo / 'tests'))
    import native_toolchain
    import plugin_test
    import wire_client
    source = Path(__file__).with_name('prefix_plugin.c')
    current_header = repo / 'src/pluginapi/plugin.h'
    prior_header = prior / 'src/pluginapi/plugin.h'
    record = {
        'status': 'preparing', 'platform': platform.platform(),
        'scope': 'same current-header C11 module on one locally retained prior host and the current host',
        'limitations': [
            'Retained local Mach-O binary provenance inferred from clean checkout, build paths, object and binary timestamps; not a signed release or reproducible rebuild.',
            'Repository-authored consumer invokes appended JSON calls only when the host table covers both slots.',
            'One local platform and prior host only; no Windows or independent publisher acceptance.',
        ],
        'prior_checkout': {
            'path': str(prior),
            'commit': checked(['git', '-C', str(prior), 'rev-parse', 'HEAD']),
            'commit_description': checked(['git', '-C', str(prior), 'show', '-s', '--format=%H %ad %s', '--date=iso-strict', 'HEAD']),
            'tracked_status': checked(['git', '-C', str(prior), 'status', '--porcelain', '--untracked-files=no']),
            'header_commit': checked(['git', '-C', str(prior), 'log', '-1', '--format=%H %ad %s', '--date=iso-strict', '--', 'src/pluginapi/plugin.h']),
        },
        'headers': {},
        'source_sha256': digest(source), 'runner_sha256': digest(__file__),
        'support_sha256': {name: digest(repo / 'tests' / name) for name in ('native_toolchain.py', 'plugin_test.py', 'wire_client.py')},
        'compiler': str(args.compiler.resolve()),
        'compiler_version': native_toolchain.compiler_version(args.compiler),
        'hosts': {},
    }
    report = root / 'historical-abi.json'
    try:
        assert not record['prior_checkout']['tracked_status'], 'prior tracked checkout is dirty'
        for label, header in [('current', current_header), ('prior', prior_header)]:
            copied = root / f'{label}-plugin.h'
            shutil.copy2(header, copied)
            record['headers'][label] = {'path': str(header), 'sha256': digest(header), 'copied_path': str(copied)}
        provenance_paths = [prior / 'build-check/CMakeCache.txt', prior / 'build-check/build.ninja',
                            prior / 'build-check/src/CMakeFiles/plusmc-core.dir/pluginapi/plugin_host.cpp.o',
                            prior / 'build-check/src/libplusmc-core.a']
        record['prior_build_files'] = {str(path): {'sha256': digest(path), 'mtime_ns': path.stat().st_mtime_ns, 'size': path.stat().st_size} for path in provenance_paths}
        for label, binary in [('prior', args.prior_server.resolve()), ('current', args.current_server.resolve())]:
            record['hosts'][label] = {'server': str(binary), 'sha256': digest(binary), 'size': binary.stat().st_size, 'mtime_ns': binary.stat().st_mtime_ns}
        sdk = root / 'sdk/pluginapi'
        sdk.mkdir(parents=True, exist_ok=True)
        shutil.copy2(current_header, sdk / 'plugin.h')
        module = root / ('historical-abi' + native_toolchain.module_suffix())
        record['compile_command'] = native_toolchain.compile_module(args.compiler, source, sdk.parent, module, 'c')
        record['module_sha256'] = digest(module)
        old_module = root / ('old-consumer' + native_toolchain.module_suffix())
        old_source = root / 'old-consumer.c'
        old_source.write_text('#define PMC_PRIOR_HEADER 1\n' + source.read_text())
        record['prior_compile_command'] = native_toolchain.compile_module(
            args.compiler, old_source, prior / 'src', old_module, 'c')
        record['prior_module_sha256'] = digest(old_module)
        record['hosts']['prior-header-current-host'] = dict(record['hosts']['current'])
        if args.prepare_only:
            record['status'] = 'prepared-not-executed'
            print(f'PREPARED: {report}')
            return 0
        for label, info in record['hosts'].items():
            stage = root / label
            plugin = stage / 'plugins/historical-abi'
            plugin.mkdir(parents=True, exist_ok=True)
            consumer = old_module if label == 'prior-header-current-host' else module
            shutil.copy2(consumer, plugin / module.name)
            info['consumer_sha256'] = digest(plugin / module.name)
            (plugin / '+mc-plugin.toml').write_text('name = "historical-abi"\nversion = "1.0.0"\napi = 1\nlibrary = "historical-abi"\nentry = "pmc_plugin_entry"\n')
            config = stage / 'config'
            config.mkdir(exist_ok=True)
            (config / 'eula.txt').write_text('eula=true\n')
            log = stage / 'server.log'
            argv = [info['server'], '--host', '127.0.0.1', '--port', '0', '--offline-mode',
                    '--data', str(repo / 'data/vanilla'), '--plugins', str(stage / 'plugins'),
                    '--config-dir', str(config), '--accept-eula', '--gamemode', '0']
            info['command'] = argv
            process = bot = None
            try:
                env = wire_client.server_env(None)
                env.update(PLUSMC_DAY_CYCLE='0', PLUSMC_AUTOSAVE_SECS='0')
                with log.open('wb') as stream:
                    process = wire_client.start_process(argv, cwd=stage, stdout=stream, stderr=subprocess.STDOUT, env=env)
                port = wait_ready(process, log)
                bot = plugin_test.Bot('HistoricalAbiBot', port)
                bot.join()
                bot.send_chat('/historicalabi')
                replies = plugin_test.wait_for_chat(bot, lambda line: line.startswith('historical-abi prefix-ok '), what='guarded ABI prefix command reply')
                reply = next(line for line in replies if line.startswith('historical-abi prefix-ok '))
                match = re.search(r'host_size=(\d+) compiled_size=(\d+) append_available=(\d+)', reply)
                assert match is not None, reply
                host_size, compiled_size, appended = map(int, match.groups())
                if label == 'prior':
                    assert host_size < compiled_size and appended == 0, reply
                elif label == 'prior-header-current-host':
                    assert host_size > compiled_size and appended == 0, reply
                    assert compiled_size == record['hosts']['prior']['host_table_size']
                else:
                    assert host_size == compiled_size and appended == 1, reply
                info.update(reply=reply, host_table_size=host_size, compiled_host_table_size=compiled_size, appended_available=bool(appended))
                bot.close()
                bot = None
                code, content = plugin_test.stop(process, str(log))
                process = None
                assert code == 0, content[-4000:]
                marker = 'historical-abi config_set_json + config_json = 42'
                assert content.count(marker) == int(label == 'current'), content[-4000:]
                info['json_roundtrip'] = marker in content
                info['exit_code'] = code
                markers = ['historical-abi on_load', 'historical-abi on_enable', 'historical-abi command invoked', 'historical-abi on_disable', 'historical-abi on_unload']
                positions = [content.index(marker) for marker in markers]
                assert positions == sorted(positions) and all(content.count(marker) == 1 for marker in markers), content[-4000:]
                info.update(status='passed', lifecycle_markers=markers)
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
                if log.exists():
                    info.update(log_path=str(log), log_sha256=digest(log), log_tail=log.read_text(errors='replace')[-10000:])
        record['status'] = 'passed'
        print(f'PASS: same guarded current-header C11 module ran command and full lifecycle on retained prior/current hosts: {report}')
    except BaseException as error:
        record.update(status='failed', failure=repr(error))
        raise
    finally:
        report.write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
