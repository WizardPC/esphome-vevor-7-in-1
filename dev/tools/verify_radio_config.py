#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verifies WITHOUT HARDWARE what registers the CC1101 will actually receive.

The radio spec (868.30 MHz / ±37 kHz / 11 494 baud / 200 kHz) is a hypothesis. The CC1101 only
accepts quantized values (CHANBW_E/M, DEVIATION_E/M, DRATE_E/M): this script replays *exactly*
the ESPHome component math (esphome/components/cc1101/cc1101.cpp: split_float +
set_frequency/set_filter_bandwidth/set_fsk_deviation/set_symbol_rate) on the YAML substitutions,
then recomputes the physical quantities with the datasheet formulas used by dump_config().

Writes logs/radio_config_check.json. Return code 0 if all within tolerance, 1 otherwise.
"""
from __future__ import annotations

import argparse
import math
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _common import atomic_write_json  # noqa: E402

XTAL = 26000000.0
DEV = pathlib.Path(__file__).resolve().parent.parent   # dev/
ROOT = DEV.parent                                      # repo root
DEFAULT_YAML = ROOT / "esphome" / "vevor-7in1.yaml"
OUT = DEV / "logs" / "radio_config_check.json"


def split_float(value: float, mbits: int):
    """Line-by-line port of cc1101.cpp split_float() (frexp + rounding to the bin)."""
    m_tmp, e_tmp = math.frexp(value)
    if e_tmp <= mbits:
        return 0, 0
    e = e_tmp - mbits - 1
    m = int(((m_tmp * 2 - 1) * (1 << (mbits + 1))) + 1) >> 1
    if m == (1 << mbits):
        e = e + 1
        m = 0
    return e, m


def read_subs(path: pathlib.Path) -> dict:
    txt = path.read_text()
    subs = {}
    for name in ("freq_mhz", "deviation_khz", "symbol_rate", "bw_khz"):
        m = re.search(rf'^\s*{name}:\s*"?([0-9.]+)"?', txt, re.M)
        if not m:
            raise SystemExit(f"substitution missing from the YAML: {name}")
        subs[name] = float(m.group(1))
    # other radio settings to check
    for key, default in (("num_preamble", "4"), ("packet_length", "21"),
                         ("sync_mode", "16/16"), ("crc_enable", "false"),
                         ("whitening", "false"), ("manchester", "false")):
        m = re.search(rf"^\s*{key}:\s*([^#\n]+)", txt, re.M)
        subs[key] = m.group(1).strip() if m else default
    m = re.search(r"^\s*sync1:\s*([^#\n]+)", txt, re.M)
    subs["sync1"] = m.group(1).strip() if m else ""
    m = re.search(r"^\s*sync0:\s*([^#\n]+)", txt, re.M)
    subs["sync0"] = m.group(1).strip() if m else ""
    m = re.search(r"^\s*packet_mode:\s*([^#\n]+)", txt, re.M)
    subs["packet_mode"] = m.group(1).strip() if m else "false"
    m = re.search(r"^\s*modulation_type:\s*([^#\n]+)", txt, re.M)
    subs["modulation_type"] = m.group(1).strip() if m else ""
    return subs


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--yaml", default=str(DEFAULT_YAML))
    ap.add_argument("--tol-hz", type=float, default=2000.0, help="frequency tolerance")
    args = ap.parse_args()

    y = read_subs(pathlib.Path(args.yaml))
    res: dict = {"yaml": {}, "registers": {}, "verdict": []}

    # --- frequency: set_frequency() ---
    f_hz = y["freq_mhz"] * 1e6
    word = int(f_hz * (1 << 16) / XTAL)
    FREQ2, FREQ1, FREQ0 = (word >> 16) & 0xFF, (word >> 8) & 0xFF, word & 0xFF
    f_actual = word * XTAL / (1 << 16)
    res["yaml"]["freq_hz"] = f_hz
    res["registers"]["FREQ2"] = f"0x{FREQ2:02X}"
    res["registers"]["FREQ1"] = f"0x{FREQ1:02X}"
    res["registers"]["FREQ0"] = f"0x{FREQ0:02X}"
    res["freq_actual_hz"] = f_actual
    res["freq_err_hz"] = f_actual - f_hz

    # --- bandwidth: set_filter_bandwidth() -> CHANBW_E/M of MDMCFG4 ---
    e, m = split_float(XTAL / (y["bw_khz"] * 1000.0 * 8), 2)
    CHANBW_E, CHANBW_M = e, m
    bw_actual = XTAL / (8.0 * (4 + CHANBW_M) * (1 << CHANBW_E))
    res["yaml"]["bw_hz"] = y["bw_khz"] * 1000.0
    res["registers"]["CHANBW_E"] = CHANBW_E
    res["registers"]["CHANBW_M"] = CHANBW_M
    res["bw_actual_hz"] = bw_actual
    res["bw_err_hz"] = bw_actual - y["bw_khz"] * 1000.0

    # --- deviation: set_fsk_deviation() -> DEVIATION_E/M of DEVIATN (0x15) ---
    e, m = split_float(y["deviation_khz"] * 1000.0 * (1 << 17) / XTAL, 3)
    DEVIATION_E, DEVIATION_M = e, m
    dev_actual = (8 + DEVIATION_M) * (1 << DEVIATION_E) * XTAL / (1 << 17)
    DEVIATN = (DEVIATION_E << 4) | DEVIATION_M
    res["yaml"]["dev_hz"] = y["deviation_khz"] * 1000.0
    res["registers"]["DEVIATION_E"] = DEVIATION_E
    res["registers"]["DEVIATION_M"] = DEVIATION_M
    res["registers"]["DEVIATN"] = f"0x{DEVIATN:02X}"
    res["dev_actual_hz"] = dev_actual
    res["dev_err_hz"] = dev_actual - y["deviation_khz"] * 1000.0

    # --- rate: set_symbol_rate() -> DRATE_E (MDMCFG4) / DRATE_M (MDMCFG3) ---
    e, m = split_float(y["symbol_rate"] * (1 << 28) / XTAL, 8)
    DRATE_E, DRATE_M = e, m
    sr_actual = ((256.0 + DRATE_M) * (1 << DRATE_E) / (1 << 28)) * XTAL
    MDMCFG4 = (CHANBW_E << 6) | (CHANBW_M << 4) | (DRATE_E & 0x0F)
    res["yaml"]["symbol_rate"] = y["symbol_rate"]
    res["registers"]["DRATE_E"] = DRATE_E
    res["registers"]["DRATE_M"] = DRATE_M
    res["registers"]["MDMCFG4"] = f"0x{MDMCFG4:02X}"
    res["registers"]["MDMCFG3"] = f"0x{DRATE_M:02X}"
    res["symbol_rate_actual"] = sr_actual
    res["symbol_rate_err"] = sr_actual - y["symbol_rate"]

    # --- coherence: does the deviation fit in the bandwidth? ---
    res["dev_plus_rate_over_bw2"] = (dev_actual + sr_actual / 2) / (bw_actual / 2)

    # --- misc ---
    res["yaml"]["packet_length"] = y["packet_length"]
    res["yaml"]["sync_mode"] = y["sync_mode"]
    res["yaml"]["sync_word"] = f"{y['sync1']} {y['sync0']}"
    res["yaml"]["num_preamble"] = y["num_preamble"]
    res["yaml"]["modulation_type"] = y["modulation_type"]
    res["yaml"]["crc_enable"] = y["crc_enable"]
    res["yaml"]["whitening"] = y["whitening"]
    res["yaml"]["manchester"] = y["manchester"]

    # --- verdicts ---
    v = res["verdict"]
    ok = True

    def check(name, cond, detail):
        nonlocal ok
        v.append({"check": name, "ok": bool(cond), "detail": detail})
        if not cond:
            ok = False

    check("frequency", abs(res["freq_err_hz"]) <= args.tol_hz,
          f"requested {f_hz/1e6:.6f} MHz -> actual {f_actual/1e6:.6f} MHz "
          f"(err {res['freq_err_hz']:+.1f} Hz)")
    check("deviation_vs_spec",
          abs(res["dev_err_hz"]) <= 0.10 * y["deviation_khz"] * 1000.0,
          f"requested {y['deviation_khz']:.0f} kHz -> actual {dev_actual/1000:.1f} kHz")
    check("bandwidth_vs_spec",
          abs(res["bw_err_hz"]) <= 0.25 * y["bw_khz"] * 1000.0,
          f"requested {y['bw_khz']:.0f} kHz -> actual {bw_actual/1000:.1f} kHz")
    check("rate_vs_spec", abs(res["symbol_rate_err"]) <= 0.02 * y["symbol_rate"],
          f"requested {y['symbol_rate']:.0f} -> actual {sr_actual:.0f} baud")
    # CC1101 rule: deviation + rate/2 must fit in BW/2 (otherwise aliasing)
    check("dev_plus_half_rate_in_bw",
          res["dev_plus_rate_over_bw2"] < 1.0,
          f"(dev + rate/2) / (BW/2) = {res['dev_plus_rate_over_bw2']:.2f} "
          f"(< 1 required, otherwise bit clipping)")
    # Sync word and packet length only exist for the chip's packet engine. The shipped YAML uses
    # the asynchronous path (GDO0 -> RMT, software decoder): there, the decoder finds the AA 00
    # header and checks the 21 bytes itself, and these registers play no part.
    packet_mode = y["packet_mode"].lower() == "true"
    if packet_mode:
        check("sync_16_16_ca_54", y["sync_mode"] == "16/16" and y["sync1"].upper().endswith("CA")
              and y["sync0"].upper().endswith("54"),
              f"sync_mode={y['sync_mode']} sync1={y['sync1']} sync0={y['sync0']} "
              f"(rtl_433 expects ...CA CA 54)")
    check("no_whitening_no_manchester",
          y["whitening"].lower() == "false" and y["manchester"].lower() == "false"
          and y["crc_enable"].lower() == "false",
          f"whitening={y['whitening']} manchester={y['manchester']} crc={y['crc_enable']} "
          f"(rtl_433 demodulates NRZ without whitening)")
    if packet_mode:
        check("packet_length_21", y["packet_length"] == "21",
              f"packet_length={y['packet_length']} (21 useful bytes)")
    else:
        v.append({"check": "packet_engine", "ok": True, "skipped": True,
                  "detail": "asynchronous mode (no packet_mode): sync word and packet length "
                            "are left to the software decoder, not checked"})

    res["ok"] = ok
    OUT.parent.mkdir(parents=True, exist_ok=True)
    atomic_write_json(OUT, res)

    print(f"# report -> {OUT}")
    print(f"freq   : {f_hz/1e6:.3f} MHz requested -> {f_actual/1e6:.6f} MHz "
          f"(FREQ2..0 = 0x{FREQ2:02X} 0x{FREQ1:02X} 0x{FREQ0:02X})")
    print(f"dev    : {y['deviation_khz']:.1f} kHz requested -> {dev_actual/1000:.2f} kHz "
          f"(DEVIATN=0x{DEVIATN:02X} E={DEVIATION_E} M={DEVIATION_M})")
    print(f"BW     : {y['bw_khz']:.0f} kHz requested -> {bw_actual/1000:.2f} kHz "
          f"(CHANBW_E={CHANBW_E} M={CHANBW_M})")
    print(f"rate   : {y['symbol_rate']:.0f} requested -> {sr_actual:.1f} baud "
          f"(DRATE_E={DRATE_E} M={DRATE_M}, MDMCFG4=0x{MDMCFG4:02X})")
    print(f"(dev + rate/2)/(BW/2) = {res['dev_plus_rate_over_bw2']:.2f}")
    for item in v:
        tag = "-- " if item.get("skipped") else ("OK " if item["ok"] else "KO ")
        print(f"  [{tag}] {item['check']}: {item['detail']}")
    print("VERDICT:", "OK" if ok else "KO")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
