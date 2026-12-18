#!/usr/bin/env python3
"""Exercise real native worker failures without taking down a live session."""
import os
from pathlib import Path
import sys
import tempfile
import time

import native_toolchain
import plugin_test
import plugin_loader_test
import wire_client

SOURCE = r'''
#include "pluginapi/plugin.h"
#include <cstdlib>
#include <thread>
#include <chrono>
#include <csignal>
static const pmc_host_api* api;
static void command(void*, pmc_command* cmd) {
  if (MODE == 1) std::raise(SIGABRT);
  if (MODE == 2) for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  api->reply(api->host, cmd->reply, "survivor answered");
}
static void blocked(void*) {
  for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}
static void queued(void*) {
  api->log(api->host, PMC_LOG_ERROR, "stale async callback ran");
}
static void enable(void*) {
  if (MODE == 5) {
    api->schedule_async(api->host, blocked, nullptr);
    api->schedule_async(api->host, queued, nullptr);
  }
}
static int load(const pmc_host_api* a, void**) {
  api = a;
  return a->command(a->host, NAME, NAME, command, nullptr);
}
static void disable(void*) {
  if (MODE == 4) for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}
static const pmc_plugin plugin{sizeof(pmc_plugin), PMC_PLUGIN_ABI_VERSION, NAME,
  "1.0.0", nullptr, nullptr, load, enable, disable, nullptr};
PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  if (MODE == 3) std::_Exit(73);
  return &plugin;
}
'''


def main():
    smoke = sys.argv[2] == '--smoke'
    server, data, compiler = (Path(x).resolve() for x in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='native-worker-') as tmp:
        root = Path(tmp)
        for mode, name in enumerate(('survivor', 'crashprobe', 'hangprobe', 'entryprobe', 'stopprobe', 'asyncprobe')):
            if smoke and mode in (1, 2):
                continue
            plugin = root / 'plugins' / name
            plugin.mkdir(parents=True)
            source = root / f'{name}.cpp'
            source.write_text(f'#define MODE {mode}\n#define NAME "{name}"\n' + SOURCE)
            native_toolchain.compile_module(compiler, source, Path(__file__).resolve().parents[1] / 'src',
                                             plugin / (name + native_toolchain.module_suffix()))
            (plugin / '+mc-plugin.toml').write_text(
                f'name = "{name}"\nversion = "1.0.0"\napi = 1\nlibrary = "{name}"\n')
        log = root / 'server.log'
        if smoke:
            proc, handle = plugin_loader_test.start(str(server), str(root / 'plugins'), str(log),
                                                    wire_client.server_env(None))
            try:
                for marker in ('entryprobe: load failed', 'plugins: enabled survivor', 'listening on',
                               'asyncprobe: native worker timeout'):
                    plugin_loader_test.wait_for_log(log, marker)
                assert proc.poll() is None
            finally:
                code = plugin_loader_test.stop(proc, handle)
            content = log.read_text(errors='replace')
            assert code == 0 and 'stopprobe: native worker timeout' in content, content[-3000:]
            assert 'stale async callback ran' not in content
            print('PASS entry exit, async timeout, queued callback retirement and shutdown timeout')
            return
        proc, port = plugin_test.start(str(server), str(data), ['--plugins', str(root / 'plugins')],
                                       str(log), dict(os.environ, PLUSMC_AUTOSAVE_SECS='0'))
        bot = None
        try:
            plugin_test.wait_for_log(log, 'entryprobe: load failed')
            bot = plugin_test.Bot('WorkerProbe', port)
            bot.join()
            for name, reason in [('crashprobe', 'disconnected'), ('hangprobe', 'timeout')]:
                start = time.monotonic()
                bot.send_chat('/' + name)
                plugin_test.wait_for_log(log, f'{name}: native worker {reason}', timeout=8)
                bot.send_chat('/survivor')
                plugin_test.wait_for_chat(bot, lambda s: 'survivor answered' in s, what=name)
                assert time.monotonic() - start < 10
                assert proc.poll() is None
        finally:
            if bot:
                bot.close()
            code, content = plugin_test.stop(proc, str(log))
            assert code == 0, content[-3000:]
        assert 'stopprobe: native worker timeout' in content, content[-3000:]
        assert 'asyncprobe: native worker timeout' in content, content[-3000:]
        assert 'stale async callback ran' not in content
        print('PASS entry exit, command abort, command timeout, healthy peer and shutdown timeout')


if __name__ == '__main__':
    main()
