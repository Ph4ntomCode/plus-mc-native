#!/usr/bin/env python3
"""Exercise the signed Frost example with two protocol clients and a world restart."""
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

import plugin_test as p
from native_stack_test import command, digest, equipment, set_slot

EXAMPLE = Path(__file__).resolve().parents[1] / 'examples/frost'
# Player menu slot -> observer equipment slot, vanilla item, label, enchantment and level.
PIECES = {36: (0, 1050, 'Glacier Edge', 33, 4),
          8: (2, 1087, 'Rimewalk Boots', 14, 2),
          7: (3, 1086, 'Permafrost Greaves', 38, 3),
          6: (4, 1085, 'Icebound Cuirass', 28, 4),
          5: (5, 1084, 'Crown of Winter', 31, 3)}


def check_piece(value, piece):
    _, item, label, enchant, level = piece
    assert value and value['item'] == item and value['count'] == 1, (piece, value)
    assert value['label'] == {'text': label, 'color': 'aqua'}, value
    assert value['ench'] == [(enchant, level)], value


def creative(bot, slot, stack):
    bot.send(0x39, struct.pack('>h', slot) + stack)
    updates = [set_slot(body) for pid, body in p.drain(bot, 1) if pid == 0x14]
    assert updates and updates[-1][2] == slot, updates
    return updates[-1][3]


def mode(bot, name):
    bot.send_chat('/gamemode ' + name)
    packets = p.drain(bot, 1)
    assert any(pid == 0x27 for pid, body in packets), p.chats(packets)


def health(bot):
    line, _ = command(bot, '/frost status', 'health ')
    return float(re.search(r'health ([0-9.]+)', line)[1])


def equip(bot):
    bot.send_chat('/frostkit')
    packets = []
    deadline = time.monotonic() + p.STEP_TIMEOUT
    while time.monotonic() < deadline:
        # Drive the session tick like a connected client while each queued
        # inventory write waits for the owning player to apply it.
        bot.send(0x21, b'\x01')
        packets += p.drain(bot, .1)
        lines = p.chats(packets)
        assert not any('Frost stopped' in line for line in lines), lines
        if any('Frost equipped!' in line for line in lines):
            return packets
    raise AssertionError(('kit timed out', p.chats(packets)))


def hit(bot, source, blocked):
    for _ in range(12):
        bot.send(0x21, b'\x01')
    before = health(bot)
    _, packets = command(bot, '/damage @s 4 ' + source,
                         'Could not damage' if blocked else 'Applied 4 damage')
    after = health(bot)
    hurt = {pid for pid, _ in packets if pid in (0x19, 0x2B)}
    if blocked:
        assert before == after and not hurt, (source, before, after, hurt)
    else:
        assert before > after and hurt == {0x19, 0x2B}, (source, before, after, hurt)
    return p.chats(packets)


def land(bot, protected):
    for _ in range(12):
        bot.send(0x21, b'\x01')
    command(bot, '/tp -22 110 -8', 'Teleported')
    before = health(bot)
    bot.send(0x1E, struct.pack('>dddB', -22, 105, -8, 0))
    bot.send(0x1E, struct.pack('>dddB', -22, 100, -8, 1))
    packets = p.drain(bot, .5)
    after = health(bot)
    hurt = {pid for pid, _ in packets if pid in (0x19, 0x2B)}
    if protected:
        assert before == after and not hurt, (before, after, hurt)
    else:
        assert before > after and hurt == {0x19, 0x2B}, (before, after, hurt)


def run(cli, server, data, module, evidence, prebuilt=None):
    checks = []
    report = dict(status='running', server_sha256=digest(server), module_sha256=digest(module),
                  platform=platform.platform(), test_script_sha256=digest(__file__), checks=checks)
    with tempfile.TemporaryDirectory(prefix='plusmc-frost-') as tmp:
        root = Path(tmp)
        mods, config, world = root/'mods', root/'config', root/'world'
        for directory in (mods, config, world):
            directory.mkdir()
        if prebuilt:
            for name in ('frost.pmcmod', 'frost.pub.pem'):
                shutil.copyfile(prebuilt/name, mods/name)
        else:
            subprocess.run([sys.executable, EXAMPLE/'package.py', cli, module, mods], check=True)
        report['package_sha256'] = digest(mods/'frost.pmcmod')
        report['public_key_sha256'] = digest(mods/'frost.pub.pem')
        report['source_sha256'] = {name: digest(EXAMPLE/name) for name in
                                   ('frost.cpp', '+mc-plugin.toml', 'package.py')}
        with zipfile.ZipFile(mods/'frost.pmcmod') as archive:
            targets = json.loads(archive.read('mod.json'))['server']['targets']
            host = subprocess.check_output([cli, 'host'], text=True).strip()
            assert archive.read(targets[host]['module']) == module.read_bytes()
            report['target'] = host
        (config/'eula.txt').write_text('eula=true\n')
        (config/'ops.json').write_text(json.dumps([dict(name='FrostBot', level=4,
            uuid='00000000-0000-0000-0000-000000000001', bypassesPlayerLimit=False)]))
        args = ['--mods', str(mods), '--mod-key', str(mods/'frost.pub.pem'),
                '--mods-cache', str(root/'cache'), '--config-dir', str(config), '--world', str(world)]
        env = dict(os.environ, PLUSMC_AUTOSAVE_SECS='0', PLUSMC_DAY_CYCLE='0',
                   PLUSMC_SURVIVAL_CLOCK='packet', PLUSMC_MOB_SPAWNING='0')
        for phase in ('equip', 'restart'):
            log = root/(phase + '.log')
            process = None
            players = []
            try:
                process, port = p.start(str(server), str(data), args, str(log), env)
                p.wait_for_log(log, 'mods: verified org.plusmc.example.frost 1.0.0')
                p.wait_for_log(log, 'plugins: enabled frost')
                bot = p.Bot('FrostBot', port)
                players.append(bot)
                bot.join()
                p.drain(bot, 1)
                if phase == 'equip':
                    watcher = p.Bot('FrostWatch', port)
                    players.append(watcher)
                    watcher.join()
                    p.drain(watcher, 1)
                    assert b'frostkit' not in watcher.command_tree and b'frostkit' in bot.command_tree
                    command(watcher, '/frostkit', 'You do not have permission to use this command')
                    mode(bot, 'creative')
                    plain = b'\x01' + p.varint(1050) + b'\x00\x00'
                    assert creative(bot, 36, plain)['item'] == 1050
                    command(bot, '/frostkit', 'Clear hotbar')
                    command(bot, '/frost ward', 'Place Glacier Edge')
                    command(bot, '/frost status', 'armour 0/4 | blade missing')
                    label = b'\x08\x00\x0cGlacier Edge'
                    named = plain[:-2] + b'\x01\x00\x06' + p.varint(len(label)) + label
                    assert creative(bot, 36, named)['label']['text'] == 'Glacier Edge'
                    command(bot, '/frost ward', 'Place Glacier Edge')
                    assert creative(bot, 36, b'\x00') is None
                    mode(bot, 'survival')
                    checks.append('Operator kit, occupied-slot refusal, plain and lookalike swords lack identity')
                    packets = equip(bot)
                    packets += p.drain(bot, 1)
                    slots = {i: v for w, _, i, v in (set_slot(b) for pid, b in packets if pid == 0x14) if w == 0}
                    seen = {i: v for pid, b in p.drain(watcher, 1) if pid == 0x68
                            for entity, items in [equipment(b)] if entity == bot.entity_id for i, v in items}
                    for slot, piece in PIECES.items():
                        check_piece(slots.get(slot), piece)
                        check_piece(seen.get(piece[0]), piece)
                    _, packets = command(bot, '/frostkit', 'already equipped')
                    assert not any(pid == 0x14 for pid, _ in packets)
                    checks.append('Five aqua names, vanilla bases and enchantments on both clients, idempotent equip')
                    for source in ('fall', 'freeze', 'on_fire', 'in_fire'):
                        hit(bot, source, True)
                    command(bot, '/frost ward', 'Ice Ward active')
                    command(bot, '/frost ward', 'recharging')
                    hit(bot, 'freeze', True)
                    command(bot, '/frost status', 'ward active')
                    lines = hit(bot, 'generic', True)
                    assert any('Ice Ward shattered' in line for line in lines), lines
                    hit(bot, 'generic', False)
                    command(bot, '/frost status', 'ward cooling')
                    checks.append('Fall, freezing and fire blocked, passive preserves ward, ward absorbs one hit, cooldown enforced')
                else:
                    command(bot, '/frost status', 'armour 4/4 | blade ready | ward ready')
                    command(bot, '/frostkit', 'already equipped')
                    hit(bot, 'fall', True)
                    hit(bot, 'freeze', True)
                    land(bot, True)
                    mode(bot, 'creative')
                    assert creative(bot, 8, b'\x01' + p.varint(1087) + b'\x00\x00')['item'] == 1087
                    mode(bot, 'survival')
                    command(bot, '/frost status', 'armour 3/4')
                    command(bot, '/frostkit', 'Clear hotbar')
                    land(bot, False)
                    hit(bot, 'freeze', False)
                    checks.append('Restart retains powers, actual landing and freeze hurt only after swapping to ordinary boots')
                    command(bot, '/frost ward', 'Ice Ward active')
                    time.sleep(5.5)
                    command(bot, '/frost status', 'ward cooling')
                    hit(bot, 'generic', False)
                    command(bot, '/frost status', 'ward cooling')
                    time.sleep(9)
                    command(bot, '/frost status', 'ward ready')
                    command(bot, '/frost ward', 'Ice Ward active')
                    checks.append('Unspent ward expires before the next hit and can be activated after recharge')
                code, output = p.stop(process, str(log))
                process = None
                assert code == 0 and 'worker stopped' not in output, output[-2000:]
                assert (world/'inventory.dat').is_file()
            except BaseException as exc:
                report.update(status='failed', failure=repr(exc))
                if log.exists():
                    print(log.read_text(errors='replace')[-2400:])
                raise
            finally:
                for player in players:
                    player.close()
                if process is not None and process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
                if report['status'] == 'failed':
                    evidence.write_text(json.dumps(report, indent=2) + '\n')
    report.update(status='passed', origin='PlusMC repository example')
    evidence.write_text(json.dumps(report, indent=2) + '\n')
    print('PASS: signed Frost kit, equipment packets, abilities and restart')


if __name__ == '__main__':
    run(*(Path(arg).resolve() for arg in sys.argv[1:]))
