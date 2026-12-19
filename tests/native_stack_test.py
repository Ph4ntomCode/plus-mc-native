#!/usr/bin/env python3
"""Live native stack ABI, packet synchronization, reconnect and restart checks."""
import hashlib
import json
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path
import native_toolchain
import plugin_test as p
from nbt_component import rd_nbt_tree

HERE = Path(__file__).resolve().parent
FIXTURE = HERE / 'fixtures/stack_plugin.cpp'


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def stack(body, pos=0):
    count, pos = p.rd_varint(body, pos)
    if not count:
        return None, pos
    item, pos = p.rd_varint(body, pos)
    added, pos = p.rd_varint(body, pos)
    removed, pos = p.rd_varint(body, pos)
    assert removed == 0
    result = dict(item=item, count=count, damage=0, ench=[])
    for _ in range(added):
        kind, pos = p.rd_varint(body, pos)
        if kind == 3:
            result['damage'], pos = p.rd_varint(body, pos)
        elif kind == 6:
            result['label'], pos = rd_nbt_tree(body, pos)
        elif kind == 13:
            length, pos = p.rd_varint(body, pos)
            for _ in range(length):
                enchantment, pos = p.rd_varint(body, pos)
                level, pos = p.rd_varint(body, pos)
                result['ench'].append((enchantment, level))
        else:
            raise AssertionError(f'unexpected fixture component {kind}')
    return result, pos


def set_slot(body):
    window, pos = p.rd_varint(body)
    revision, pos = p.rd_varint(body, pos)
    index = p.struct.unpack('>h', body[pos:pos+2])[0]
    value, pos = stack(body, pos+2)
    assert pos == len(body)
    return window, revision, index, value


def content(body):
    window, pos = p.rd_varint(body)
    revision, pos = p.rd_varint(body, pos)
    length, pos = p.rd_varint(body, pos)
    slots = []
    for _ in range(length):
        value, pos = stack(body, pos)
        slots.append(value)
    _, pos = stack(body, pos)
    assert pos == len(body)
    return window, revision, slots


def equipment(body):
    entity, pos = p.rd_varint(body)
    slots = []
    while True:
        index = body[pos]
        value, pos = stack(body, pos+1)
        slots.append((index & 127, value))
        if not index & 128:
            break
    assert pos == len(body)
    return entity, slots


def sword(value):
    assert value and value['count'] == 1 and value['damage'] == 7, value
    assert sorted(level for _, level in value['ench']) == [3, 10], value


def command(bot, text, expected):
    bot.send_chat(text)
    packets = []
    deadline = p.time.time()+p.STEP_TIMEOUT
    while p.time.time() < deadline:
        packets += p.drain(bot, timeout=.5)
        lines = p.chats(packets)
        assert not any('FAIL ' in line for line in lines), lines
        match = next((line for line in lines if expected in line), None)
        if match:
            return match, packets
    raise AssertionError(f'{text}: expected {expected!r}, got {p.chats(packets)}')


def get(bot, name='StackBot', slot=0):
    line, packets = command(bot, f'/stack get {name} {slot}', 'stack get')
    assert 'item=minecraft:diamond_' in line and 'count=1 damage=7' in line, line
    assert 'ench=2 minecraft:sharpness=10 minecraft:unbreaking=3' in line, line
    return int(re.search(r'rev=(\d+)', line)[1]), packets


def run(server, data, compiler, evidence_path):
    record = dict(status='running', server_sha256=digest(server), fixture_sha256=digest(FIXTURE),
                  test_script_sha256=digest(__file__), checks=[])
    process = bot = observer = None
    log = None
    try:
        with tempfile.TemporaryDirectory(prefix='plusmc-native-stack-') as temporary:
            root = Path(temporary)
            plugins = root/'plugins'
            plugin = plugins/'stack-probe'
            plugin.mkdir(parents=True)
            config = root/'config'
            config.mkdir()
            (config/'eula.txt').write_text('eula=true\n')
            world = root/'world'
            world.mkdir()
            module = plugin/('stack-probe'+native_toolchain.module_suffix())
            record['compile_command'] = native_toolchain.compile_module(compiler, FIXTURE, HERE.parent/'src', module)
            record['module_sha256'] = digest(module)
            (plugin/'+mc-plugin.toml').write_text('name = "stack-probe"\nversion = "1.0.0"\napi = 1\nlibrary = "stack-probe"\nentry = "pmc_plugin_entry"\n')
            env = dict(os.environ, PLUSMC_KEEPALIVE_MS='1200', PLUSMC_KEEPALIVE_TIMEOUT_MS='4000',
                       PLUSMC_DAY_CYCLE='0', PLUSMC_SURVIVAL_CLOCK='packet', PLUSMC_AUTOSAVE_SECS='0')
            args = ['--plugins', str(plugins), '--config-dir', str(config), '--world', str(world), '--gamemode', '1']
            log = root/'server.log'
            process, port = p.start(str(server), str(data), args, str(log), env)
            p.wait_for_log(log, 'plugins: enabled stack-probe')
            bot = p.Bot('StackBot', port)
            bot.join()
            observer = p.Bot('StackWatch', port)
            observer.join()
            p.drain(bot)
            p.drain(observer)
            _, packets = command(bot, '/stack pair', 'stack queued a=1 b=1')
            _, more = command(bot, '/stack status', 'stack status a=0 b=-5')
            packets += more
            revision, more = get(bot)
            packets += more
            sets = [set_slot(body) for pid, body in packets if pid == 0x14]
            own = [value for window, _, index, value in sets if window == 0 and index == 36]
            assert own, sets
            sword(own[-1])
            equipment_packets = [equipment(body) for pid, body in p.drain(observer) if pid == 0x68]
            equipped = [value for entity, slots in equipment_packets if entity == bot.entity_id for index, value in slots if index == 0]
            assert equipped, equipment_packets
            sword(equipped[-1])
            record['checks'].append('queued compare-and-replace applies once, stale second receipt, damage/enchantments reach inventory and observer equipment packets')
            command(bot, '/stack bounds', 'PASS bounds')
            command(bot, '/stack invalid', 'PASS invalid')
            command(bot, '/stack consume', 'stack status a=0 b=-5')
            command(bot, '/stack status', 'stack status a=-9 b=-9')
            command(bot, '/stack noop', 'stack queued a=1 b=1')
            command(bot, '/stack status', 'stack status a=0 b=-5')
            newer, _ = get(bot)
            assert newer > revision
            record['checks'].append('atomic bounded read, invalid item/count/damage/enchantment refusals, receipt consumption, no-op revision advancement')
            line, _ = command(bot, '/stack table', 'stack table')
            x, y, z = map(int, line.split()[-3:])
            p.use_item_on(bot, x, y, z, 1, 201)
            packets = p.drain(bot)
            windows = [p.rd_varint(body)[0] for pid, body in packets if pid == 0x3C]
            assert windows, [pid for pid, _ in packets]
            window = windows[-1]
            opened = [content(body) for pid, body in packets if pid == 0x12]
            initial = next(row for row in opened if row[0] == window)
            _, packets = command(bot, '/stack set', 'stack queued a=1 b=99')
            _, more = command(bot, '/stack status', 'stack status a=0')
            packets += more
            mapped = [row for row in map(set_slot, [body for pid, body in packets if pid == 0x14]) if row[0] == window and row[2] == 37]
            assert mapped, packets
            sword(mapped[-1][3])
            _, packets = command(bot, '/stack set StackBot 39', 'stack queued a=1 b=99')
            _, more = command(bot, '/stack status', 'stack status a=0')
            packets += more
            resync = [content(body) for pid, body in packets if pid == 0x12]
            assert any(cid == window and state > initial[1] and len(slots) == 46 for cid, state, slots in resync), resync
            get(bot, slot=39)
            record['checks'].append('crafting-menu hotbar mapping and full current-menu resync for armor outside menu')
            before, _ = get(bot)
            bot.close()
            bot = None
            p.wait_for_log(str(log), 'StackBot disconnected')
            command(observer, '/stack missing StackBot', 'PASS missing')
            bot = p.Bot('StackBot', port)
            bot.join()
            after, packets = get(bot)
            assert after != before
            get(bot, slot=39)
            command(bot, '/stack stale', 'PASS stale')
            record['checks'].append('disconnect returns no-player, UUID reconnect restores components with a fresh revision, old revision rejected')
            code, saved_log = p.stop(process, str(log))
            process = None
            assert code == 0, saved_log[-2000:]
            bot.close()
            observer.close()
            bot = observer = None
            assert (world/'inventory.dat').is_file()
            log = root/'restart.log'
            process, port = p.start(str(server), str(data), args, str(log), env)
            bot = p.Bot('StackBot', port)
            bot.join()
            get(bot)
            get(bot, slot=39)
            record['checks'].append('shutdown/restart restores complete enchanted damaged sword and helmet from UUID inventory.dat')
            command(bot, '/stack limit', 'PASS limit')
            record['checks'].append('owner receipt retention hard bound of 128')
            code, saved_log = p.stop(process, str(log))
            process = None
            assert code == 0, saved_log[-2000:]
            record['status'] = 'passed'
    except Exception as error:
        record['status'] = 'failed'
        record['error'] = str(error)
        if log and log.exists():
            record['server_log_tail'] = log.read_text(errors='replace')[-6000:]
        raise
    finally:
        for client in (bot, observer):
            if client:
                client.close()
        if process:
            p.stop(process, str(log))
        if evidence_path:
            evidence_path.parent.mkdir(parents=True, exist_ok=True)
            evidence_path.write_text(json.dumps(record, indent=2, sort_keys=True)+'\n')
        print(json.dumps(record, indent=2, sort_keys=True))


if __name__ == '__main__':
    run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), sys.argv[3],
        Path(sys.argv[4]).resolve() if len(sys.argv) > 4 else None)
