#!/usr/bin/env python3
"""Integration test: priming TNT opens its cell to a neighbouring fluid.

`TntBlock.useItemOn` removes the TNT block and writes air through the same
flag-3 path as a dig. The source beside it is settled and has no pending tick of
its own when it is placed last, so the only thing that can make it flow is the
prime's neighbour fan-out (`notify_block_neighbours`, session.cpp). Without
that call the air cell stays dry until the TNT's own blast, which is the
regression this file pins.

The scene is a one-cell cup at the flat fixture's y=-60 row: three solid walls
and the TNT block as the fourth. The water source goes in last, after the TNT
and walls, so nothing has scheduled it. Priming the TNT must broadcast air and
then the source's first spread (water[level=1]) into the vacated cell.

Run: tnt_prime_fluid_test.py /path/to/plusmc
"""
import os
import shutil
import sys
import tempfile
import time

import wire_client
from tnt_wire_test import (
    Bot, Session, creative_item, drain, step, wait_listening,
    read_block_update, read_spawn, rd_varint,
    CB_BLOCK_UPDATE, CB_SPAWN_ENTITY,
    ON_Y, SLOT_FLINT, ITEM_FLINT_AND_STEEL,
    TYPE_PRIMED_TNT, HOST,
)

# This scene has its own corner: tnt_wire_test uses z=4 and z=18..20, and
# explosion_fluid_test uses z=10..13. The TNT is the cup's east wall.
SOURCE = (2, ON_Y, 7)
WALLS = [(1, ON_Y, 7), (2, ON_Y, 6), (2, ON_Y, 8)]
TNT_CELL = (3, ON_Y, 7)
SCRATCH = (8, ON_Y, 1)
STAND = (4.5, float(ON_Y), 7.0)

# Slower than tnt_wire_test's 2: an 80-tick fuse is four real seconds here, so
# the 2 s observation below is entirely before the blast. The blast's own
# neighbour fan-out would otherwise schedule the source and hide a missing
# prime-side fan-out.
TICK_SCALE = 1


def setblock(session, cell, block, timeout=0.6):
    """`/setblock` through the session, returning the state id it broadcast."""
    x, y, z = cell
    packets = session.command(f"setblock {x} {y} {z} {block}", timeout=timeout)
    ids = [state for at, state in (read_block_update(b) for p, b in packets
                                   if p == CB_BLOCK_UPDATE) if at == cell]
    assert ids, f"/setblock {cell} {block} broadcast nothing"
    return ids[0]


def updates_at(packets, cell):
    return [state for at, state in
            (read_block_update(b) for p, b in packets if p == CB_BLOCK_UPDATE)
            if at == cell]


def main():
    if len(sys.argv) < 2 and not wire_client.replaying():
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1]) if len(sys.argv) > 1 else ""
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    fixtures = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures")
    world = tempfile.mkdtemp(prefix="plusmc-tnt-prime-fluid-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_TICK_SCALE"] = str(TICK_SCALE)
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    env["PLUSMC_CHUNKS_PER_TICK"] = "1000"

    proc = bot = None
    try:
        if not wire_client.replaying():
            region_dir = os.path.join(world, "dimensions", "minecraft", "overworld", "region")
            os.makedirs(region_dir, exist_ok=True)
            shutil.copyfile(os.path.join(fixtures, "r.0.0.mca"),
                            os.path.join(region_dir, "r.0.0.mca"))
            step(f"world dir: {world} (flat fixture: chunk (0,0) is plains)")
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--motd", "tnt prime fluid test",
             "--offline-mode", "--gamemode", "1", "--data", data_root, "--world", world],
            wait_listening, env=env)

        bot = Bot("PrimeFlowBot", port)
        join_packets = bot.join()
        bot.start_reader()
        join_packets += drain(bot, 1.0)
        session = Session(bot)
        attrs = [b for p, b in join_packets if p == 0x86]  # update_attributes
        assert attrs, "the join must push the attribute set (which carries the entity id)"
        bot.entity_id, _ = rd_varint(attrs[-1], 0)

        # --- build: TNT is the cup's fourth wall, source last -----------------
        creative_item(bot, SLOT_FLINT, ITEM_FLINT_AND_STEEL, 1)
        session.move_to(STAND)
        setblock(session, TNT_CELL, "minecraft:tnt")
        for cell in WALLS:
            setblock(session, cell, "minecraft:dirt")
        level1_id = setblock(session, SCRATCH, "minecraft:water[level=1]")
        source_id = setblock(session, SCRATCH, "minecraft:water")
        assert level1_id != source_id, "source and flowing states must differ"
        # The scratch water is only a state-id oracle. Remove it before the
        # source goes in, or its own spread can reach the TNT cell and make the
        # prime look fan-out-clean when it is not.
        setblock(session, SCRATCH, "minecraft:air")
        time.sleep(1.5)
        session.observe(drain(bot, 1.0))
        setblock(session, SOURCE, "minecraft:water")
        step(f"  cup built: source at {SOURCE}, TNT at {TNT_CELL}, at rest")

        control_mark = len(session.seen)
        time.sleep(2.0)
        session.observe(drain(bot, 1.0))
        control = updates_at(session.seen[control_mark:], TNT_CELL)
        assert not control, f"water entered the sealed TNT cell before the prime: {control}"
        step("  OK nothing writes the TNT cell while the wall stands")

        # --- prime: air first, then the source's level=1 spread --------------
        lit = session.light(*TNT_CELL)
        spawns = [s for s in (read_spawn(b) for p, b in lit if p == CB_SPAWN_ENTITY)
                  if s["type"] == TYPE_PRIMED_TNT]
        assert spawns, "flint and steel must prime the block"
        assert (TNT_CELL, 0) in [read_block_update(b) for p, b in lit
                                 if p == CB_BLOCK_UPDATE], \
            "the primed block must be taken away"
        step(f"  OK entity {spawns[0]['entity']} primed, its block -> air")

        lit_states = updates_at(lit, TNT_CELL)
        mark = len(session.seen)
        session.watch(2.0,
                      lambda: any(state in (level1_id, source_id)
                                  for state in lit_states + updates_at(session.seen[mark:], TNT_CELL)),
                      slice_seconds=0.05)
        states = lit_states + updates_at(session.seen[mark:], TNT_CELL)
        filled = [s for s in states if s in (level1_id, source_id)]
        assert filled, (
            f"the source never flowed into the primed TNT's cell: states at "
            f"{TNT_CELL} = {states} (level1 {level1_id}, source {source_id})")
        assert 0 in states and states.index(0) < states.index(filled[0]), (
            f"the prime's air must land first, then the flow: {states}")
        step(f"  OK prime opened {TNT_CELL} (air) and the source filled it "
             f"(state {filled[0]})")

        bot.close()
        bot = None
        return 0
    finally:
        if bot is not None:
            try:
                bot.close()
            except Exception:
                pass
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
        shutil.rmtree(world, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
