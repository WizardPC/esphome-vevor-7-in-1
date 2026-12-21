#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Presses a NAMED board button and returns the logs of the following window.

Generalizes `dump_pulses.py` (which only presses "Dump pulses"): any named button can be
pressed without reflashing. The exact press time is logged to slice the window.

Usage:
 dev/tools/press_button.py --name "Re-apply radio config" [--seconds 300] [--out logs/x.log]

Return codes:
    0  window captured, at least one log line received;
    2  technical failure (connection, button not found, exception);
    3  NULL MEASUREMENT: connection succeeded but NO log line received.
"""
from __future__ import annotations

import os
import argparse
import asyncio
import pathlib
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _common import (RC_ERROR, RC_NULL_MEASUREMENT, RC_OK,  # noqa: E402
                     atomic_write_text, key_from_yaml, maybe_await)

from aioesphomeapi import APIClient  # noqa: E402


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("VEVOR_HOST"),
                    required="VEVOR_HOST" not in os.environ,
                    help="board IP address. Fallback: VEVOR_HOST environment variable, or dev/tools/find_esp32.py to discover it")
    ap.add_argument("--key", default=None, help="base64 API key (default: ESPHOME_API_KEY env or YAML)")
    ap.add_argument("--name", required=True, help="exact button name (see --list-buttons)")
    ap.add_argument("--seconds", type=float, default=300.0)
    ap.add_argument("--out", default=None, help="output file (relative = project root)")
    ap.add_argument("--list-buttons", action="store_true")
    args = ap.parse_args()

    key = args.key or key_from_yaml()
    client = APIClient(args.host, 6053, "", noise_psk=key)
    await client.connect(login=True)
    infos, _ = await client.list_entities_services()
    buttons = {getattr(i, "name", ""): i for i in infos if type(i).__name__ == "ButtonInfo"}
    if args.list_buttons:
        for name in sorted(buttons):
            print(f"  {name}")
        await client.disconnect()
        return RC_OK

    button = buttons.get(args.name)
    if button is None:
        print("available buttons:", ", ".join(sorted(buttons)) or "(none)", file=sys.stderr)
        await client.disconnect()
        print(f"# ERROR: button \"{args.name}\" not found", file=sys.stderr)
        return RC_ERROR

    lines: list[str] = []

    def on_log(msg):
        text = msg.message.decode("utf-8", "replace") if isinstance(msg.message, bytes) else msg.message
        lines.append(text)

    await maybe_await(client.subscribe_logs(on_log, log_level=7))
    await asyncio.sleep(1.0)

    t0 = time.strftime("%H:%M:%S", time.gmtime())
    print(f"[{t0} UTC] pressing \"{args.name}\"")
    await maybe_await(client.button_command(button.key))

    await asyncio.sleep(args.seconds)
    t1 = time.strftime("%H:%M:%S", time.gmtime())
    print(f"[{t1} UTC] end of window ({args.seconds:.0f} s) — {len(lines)} line(s) received")

    if args.out:
        header = f"# press \"{args.name}\" at {t0} UTC, window {args.seconds:.0f} s (end {t1} UTC)"
        print(f"-> {atomic_write_text(args.out, header + '\n' + '\n'.join(lines) + '\n')}")

    for text in lines:
        if any(k in text for k in ("capture #", "pulses", "frame extracted", "V7IN1", "GDO0",
                                   "PLL", "cc1101", "CC1101")):
            print("  LOG:", text.strip()[:300])
    await client.disconnect()
    if not lines:
        print("# NULL MEASUREMENT — no log line received: nothing was measured", file=sys.stderr)
        return RC_NULL_MEASUREMENT
    return RC_OK


if __name__ == "__main__":
    try:
        raise SystemExit(asyncio.run(main()))
    except SystemExit:
        raise
    except Exception as exc:
        print(f"# ERROR: {type(exc).__name__}: {exc}", file=sys.stderr)
        raise SystemExit(RC_ERROR)
