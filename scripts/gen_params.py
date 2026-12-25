#!/usr/bin/env python3
"""Generate C++ and Scala parameter files from Config/param.cfg.

The cfg is the single source of truth for v2.1 numeric parameters. This script
validates all cross-parameter constraints, derives widths, and writes:
  RefModel/v2.1/Common/GeneratedParams.hpp
  Design/Cache/src/main/scala/furina/dcache/GeneratedParamConfig.scala
"""
from __future__ import annotations

import argparse
import configparser
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CFG = ROOT / "Config" / "param.cfg"
DEFAULT_CPP = ROOT / "RefModel" / "v2.1" / "Common" / "GeneratedParams.hpp"
DEFAULT_SCALA = ROOT / "Design" / "Cache" / "src" / "main" / "scala" / "furina" / "dcache" / "GeneratedParamConfig.scala"

SECTIONS = {"common", "dcache", "icache"}
POLICIES = {"fifo": "FifoPolicy", "lru": "LruPolicy", "plru": "PlruPolicy"}


def is_pow2(v: int) -> bool:
    return v > 0 and (v & (v - 1)) == 0


def bits_for(n: int) -> int:
    width = 0
    value = 1
    while value < n:
        value *= 2
        width += 1
    return max(1, width)


def fail(msg: str) -> None:
    raise SystemExit(f"[param.cfg] {msg}")


def read_cfg(path: Path):
    if not path.exists():
        fail(f"missing config: {path}")
    cp = configparser.ConfigParser()
    cp.read(path)
    missing_sections = SECTIONS - set(cp.sections())
    if missing_sections:
        fail(f"missing sections: {sorted(missing_sections)}")

    def get_int(section: str, key: str) -> int:
        if not cp.has_option(section, key):
            fail(f"missing key: [{section}] {key}")
        try:
            return cp.getint(section, key)
        except ValueError:
            fail(f"[{section}] {key} must be an integer")

    common = {k: get_int("common", k) for k in ("block_size", "data_width", "addr_width")}
    dc_keys = (
        "num_sets", "num_ways", "mshr_entries", "mshr_max_pending",
        "mshr_slots", "mshr_max_entries", "mshr_fill_slots",
        "wbb_data_slots", "wbb_track_entries", "id_width",
        "num_bus_outstanding", "resp_queue_depth",
    )
    ic_keys = (
        "num_sets", "num_ways", "mshr_entries", "mshr_max_pending",
        "shared_slots", "shared_fill_slots", "id_width",
        "num_bus_outstanding", "resp_queue_depth",
    )
    dcache = {k: get_int("dcache", k) for k in dc_keys}
    icache = {k: get_int("icache", k) for k in ic_keys}
    for section, data in (("dcache", dcache), ("icache", icache)):
        key = "default_policy"
        if not cp.has_option(section, key):
            fail(f"missing key: [{section}] {key}")
        policy = cp.get(section, key).strip().lower()
        if policy not in POLICIES:
            fail(f"[{section}] {key} must be one of {sorted(POLICIES)}")
        data[key] = policy
    return common, dcache, icache


def validate(common, dcache, icache):
    # Platform constraints shared with Common/CacheTypes.hpp.
    if common["block_size"] != 64:
        fail("common.block_size is fixed to 64 in the current platform model")
    if common["data_width"] != 32:
        fail("common.data_width is fixed to 32 in the current platform model")
    if common["addr_width"] != 32:
        fail("common.addr_width is fixed to 32 in the current platform model")
    if not is_pow2(common["block_size"]):
        fail("common.block_size must be power of two")
    byte_width = common["data_width"] // 8
    if byte_width < 1 or not is_pow2(byte_width):
        fail("data_width/8 must be a positive power of two")
    if common["block_size"] % byte_width:
        fail("block_size must be an integer multiple of data_width/8")
    words = common["block_size"] // byte_width
    if words < 2:
        fail("words_per_block must be >= 2")

    for name, d in (("dcache", dcache), ("icache", icache)):
        for key in ("num_sets", "num_ways", "mshr_entries", "mshr_max_pending",
                    "num_bus_outstanding"):
            if not is_pow2(d[key]):
                fail(f"[{name}] {key} must be a positive power of two")
        if d["resp_queue_depth"] < 1:
            fail(f"[{name}] resp_queue_depth must be >= 1")
        if not (1 <= d["id_width"] < 32):
            fail(f"[{name}] id_width must be in [1, 31]")
        byte_width_log2 = bits_for(byte_width)
        index_width = bits_for(d["num_sets"])
        offset_width = bits_for(common["block_size"])
        tag_width = common["addr_width"] - offset_width - index_width
        if tag_width <= 0:
            fail(f"[{name}] tag width must be positive (addr_width too small)")
        bus_id_width = bits_for(d["num_bus_outstanding"])
        mshr_id_width = bits_for(d["mshr_entries"])
        if mshr_id_width > bus_id_width:
            fail(f"[{name}] mshr id width exceeds bus id width")
        max_inflight = max(
            d["mshr_entries"] * d["mshr_max_pending"],
            d["mshr_slots"] if name == "dcache" else d["shared_slots"],
        )
        required_id_bits = max_inflight + 1 + d["resp_queue_depth"]
        if (1 << d["id_width"]) < required_id_bits:
            fail(f"[{name}] id_width={d['id_width']} too small: needs {required_id_bits} in-flight slots")
        d["_byte_width_log2"] = byte_width_log2
        d["_index_width"] = index_width
        d["_offset_width"] = offset_width
        d["_tag_width"] = tag_width
        d["_words_per_block"] = words
        d["_word_off_width"] = bits_for(words)
        d["_line_width"] = words * common["data_width"]
        d["_bus_id_width"] = bus_id_width
        d["_mshr_id_width"] = mshr_id_width
        d["_max_inflight"] = max_inflight

    d = dcache
    if not is_pow2(d["mshr_slots"]):
        fail("[dcache] mshr_slots must be a positive power of two")
    if not is_pow2(d["mshr_max_entries"]):
        fail("[dcache] mshr_max_entries must be a positive power of two")
    if d["mshr_max_entries"] > d["mshr_slots"]:
        fail("[dcache] mshr_max_entries must be <= mshr_slots")
    if not (1 <= d["mshr_fill_slots"] <= d["mshr_max_entries"]):
        fail("[dcache] mshr_fill_slots must be in [1, mshr_max_entries]")
    for key in ("wbb_data_slots", "wbb_track_entries"):
        if not is_pow2(d[key]):
            fail(f"[dcache] {key} must be a positive power of two")
    if d["wbb_track_entries"] > d["num_bus_outstanding"]:
        fail("[dcache] wbb_track_entries must be <= num_bus_outstanding")
    if bits_for(d["mshr_max_entries"]) > d["_bus_id_width"]:
        fail("[dcache] mshr_entry id width exceeds bus id width")
    if bits_for(d["wbb_track_entries"]) > d["_bus_id_width"]:
        fail("[dcache] wbb track id width exceeds bus id width")
    d["_mshr_entry_id_width"] = bits_for(d["mshr_max_entries"])
    d["_mshr_slot_index_width"] = bits_for(d["mshr_slots"])
    d["_mshr_fill_slot_width"] = bits_for(d["mshr_fill_slots"])
    d["_wbb_data_slot_width"] = bits_for(d["wbb_data_slots"])
    d["_wbb_track_id_width"] = bits_for(d["wbb_track_entries"])
    d["_wbb_id_width"] = bits_for(d["wbb_data_slots"])
    d["_pending_cnt_width"] = bits_for(d["mshr_max_pending"] + 1)

    i = icache
    if not is_pow2(i["shared_slots"]):
        fail("[icache] shared_slots must be a positive power of two")
    if not is_pow2(i["shared_fill_slots"]):
        fail("[icache] shared_fill_slots must be a positive power of two")
    if i["shared_fill_slots"] > i["shared_slots"]:
        fail("[icache] shared_fill_slots must be <= shared_slots")
    if bits_for(i["shared_slots"]) > i["_bus_id_width"]:
        fail("[icache] shared entry id width exceeds bus id width")
    i["_shared_entry_count"] = i["shared_slots"]
    i["_shared_entry_id_width"] = bits_for(i["shared_slots"])
    i["_shared_slot_index_width"] = bits_for(i["shared_slots"])
    i["_shared_fill_slot_width"] = bits_for(i["shared_fill_slots"])
    i["_pending_cnt_width"] = bits_for(i["mshr_max_pending"] + 1)


def gen_cpp(common, dcache, icache) -> str:
    def c(name: str, value) -> str:
        return f"        inline constexpr int {name} = {value};"

    d = dcache
    i = icache
    lines = [
        "#pragma once",
        "// Generated by scripts/gen_params.py from Config/param.cfg.",
        "// Do not edit this file by hand; edit Config/param.cfg and regenerate.",
        "",
        "namespace cache {",
        "namespace params {",
        "",
        "namespace common {",
        c("DATA_WIDTH", common["data_width"]),
        c("ADDR_WIDTH", common["addr_width"]),
        c("BLOCK_SIZE", common["block_size"]),
        c("BYTE_WIDTH", common["data_width"] // 8),
        c("WORDS_PER_BLOCK", d["_words_per_block"]),
        "} // namespace common",
        "",
        "namespace dcache {",
        c("NUM_SETS", d["num_sets"]),
        c("NUM_WAYS", d["num_ways"]),
        c("MSHR_ENTRIES", d["mshr_entries"]),
        c("MSHR_MAX_PENDING", d["mshr_max_pending"]),
        c("MSHR_SLOTS", d["mshr_slots"]),
        c("MSHR_MAX_ENTRIES", d["mshr_max_entries"]),
        c("MSHR_FILL_SLOTS", d["mshr_fill_slots"]),
        c("ID_WIDTH", d["id_width"]),
        c("NUM_BUS_OUTSTANDING", d["num_bus_outstanding"]),
        c("WBB_DATA_SLOTS", d["wbb_data_slots"]),
        c("WBB_TRACK_ENTRIES", d["wbb_track_entries"]),
        c("RESP_QUEUE_DEPTH", d["resp_queue_depth"]),
        c("INDEX_WIDTH", d["_index_width"]),
        c("OFFSET_WIDTH", d["_offset_width"]),
        c("TAG_WIDTH", d["_tag_width"]),
        c("WORD_OFF_WIDTH", d["_word_off_width"]),
        c("MSHR_ID_WIDTH", d["_mshr_id_width"]),
        c("MSHR_ENTRY_ID_WIDTH", d["_mshr_entry_id_width"]),
        c("MSHR_SLOT_INDEX_WIDTH", d["_mshr_slot_index_width"]),
        c("MSHR_FILL_SLOT_WIDTH", d["_mshr_fill_slot_width"]),
        c("BUS_ID_WIDTH", d["_bus_id_width"]),
        c("WBB_ID_WIDTH", d["_wbb_id_width"]),
        c("WBB_DATA_SLOT_WIDTH", d["_wbb_data_slot_width"]),
        c("WBB_TRACK_ID_WIDTH", d["_wbb_track_id_width"]),
        c("MAX_FIXED_MSHR_PENDING", d["mshr_entries"] * d["mshr_max_pending"]),
        c("MAX_MSHR_PENDING", d["_max_inflight"]),
        f'        inline constexpr const char* DEFAULT_POLICY_NAME = "{d["default_policy"]}";',
        f"#define DCACHE_DEFAULT_POLICY_TYPE {POLICIES[d['default_policy']]}",
        "} // namespace dcache",
        "",
        "namespace icache {",
        c("NUM_SETS", i["num_sets"]),
        c("NUM_WAYS", i["num_ways"]),
        c("MSHR_ENTRIES", i["mshr_entries"]),
        c("MSHR_MAX_PENDING", i["mshr_max_pending"]),
        c("MSHR_SHARED_SLOTS", i["shared_slots"]),
        c("MSHR_SHARED_ENTRY_COUNT", i["_shared_entry_count"]),
        c("MSHR_SHARED_FILL_SLOTS", i["shared_fill_slots"]),
        c("ID_WIDTH", i["id_width"]),
        c("NUM_BUS_OUTSTANDING", i["num_bus_outstanding"]),
        c("RESP_QUEUE_DEPTH", i["resp_queue_depth"]),
        c("FETCH_BYTES", common["block_size"]),
        c("LINE_WIDTH", i["_line_width"]),
        c("INDEX_WIDTH", i["_index_width"]),
        c("OFFSET_WIDTH", i["_offset_width"]),
        c("TAG_WIDTH", i["_tag_width"]),
        c("WORD_OFF_WIDTH", i["_word_off_width"]),
        c("MSHR_ID_WIDTH", i["_mshr_id_width"]),
        c("MSHR_SHARED_ENTRY_ID_WIDTH", i["_shared_entry_id_width"]),
        c("MSHR_SHARED_SLOT_INDEX_WIDTH", i["_shared_slot_index_width"]),
        c("MSHR_SHARED_FILL_SLOT_WIDTH", i["_shared_fill_slot_width"]),
        c("BUS_ID_WIDTH", i["_bus_id_width"]),
        c("MAX_FIXED_MSHR_PENDING", i["mshr_entries"] * i["mshr_max_pending"]),
        c("MAX_MSHR_PENDING", i["_max_inflight"]),
        f'        inline constexpr const char* DEFAULT_POLICY_NAME = "{i["default_policy"]}";',
        f"#define ICACHE_DEFAULT_POLICY_TYPE {POLICIES[i['default_policy']]}",
        "} // namespace icache",
        "",
        "} // namespace params",
        "} // namespace cache",
        "",
    ]
    return "\n".join(lines)


def gen_scala(common, dcache, icache) -> str:
    def s(indent: str, name: str, value) -> str:
        if isinstance(value, str):
            return f'{indent}val {name}: String = "{value}"'
        return f"{indent}val {name}: Int = {value}"

    d = dcache
    i = icache
    lines = [
        "package furina.dcache",
        "",
        "// Generated by scripts/gen_params.py from Config/param.cfg.",
        "// Do not edit this file by hand; edit Config/param.cfg and regenerate.",
        "object GeneratedParamConfig {",
        "    object Common {",
        s("        ", "BLOCK_SIZE", common["block_size"]),
        s("        ", "DATA_WIDTH", common["data_width"]),
        s("        ", "ADDR_WIDTH", common["addr_width"]),
        "    }",
        "    object DCache {",
        s("        ", "NUM_SETS", d["num_sets"]),
        s("        ", "NUM_WAYS", d["num_ways"]),
        s("        ", "MSHR_ENTRIES", d["mshr_entries"]),
        s("        ", "MSHR_MAX_PENDING", d["mshr_max_pending"]),
        s("        ", "MSHR_SLOTS", d["mshr_slots"]),
        s("        ", "MSHR_MAX_ENTRIES", d["mshr_max_entries"]),
        s("        ", "MSHR_FILL_SLOTS", d["mshr_fill_slots"]),
        s("        ", "WBB_DATA_SLOTS", d["wbb_data_slots"]),
        s("        ", "WBB_TRACK_ENTRIES", d["wbb_track_entries"]),
        s("        ", "ID_WIDTH", d["id_width"]),
        s("        ", "NUM_BUS_OUTSTANDING", d["num_bus_outstanding"]),
        s("        ", "RESP_QUEUE_DEPTH", d["resp_queue_depth"]),
        s("        ", "DEFAULT_POLICY", d["default_policy"]),
        "    }",
        "    object ICache {",
        s("        ", "NUM_SETS", i["num_sets"]),
        s("        ", "NUM_WAYS", i["num_ways"]),
        s("        ", "MSHR_ENTRIES", i["mshr_entries"]),
        s("        ", "MSHR_MAX_PENDING", i["mshr_max_pending"]),
        s("        ", "MSHR_SHARED_SLOTS", i["shared_slots"]),
        s("        ", "MSHR_SHARED_FILL_SLOTS", i["shared_fill_slots"]),
        s("        ", "ID_WIDTH", i["id_width"]),
        s("        ", "NUM_BUS_OUTSTANDING", i["num_bus_outstanding"]),
        s("        ", "RESP_QUEUE_DEPTH", i["resp_queue_depth"]),
        s("        ", "DEFAULT_POLICY", i["default_policy"]),
        "    }",
        "}",
        "",
    ]
    return "\n".join(lines)


def write_or_check(path: Path, content: str, check: bool) -> bool:
    if check:
        if not path.exists() or path.read_text() != content:
            print(f"stale: {path}", file=sys.stderr)
            return False
        return True
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content)
    print(f"generated: {path}")
    return True


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", type=Path, default=DEFAULT_CFG)
    ap.add_argument("--cpp-out", type=Path, default=DEFAULT_CPP)
    ap.add_argument("--scala-out", type=Path, default=DEFAULT_SCALA)
    ap.add_argument("--check", action="store_true", help="verify generated files match cfg")
    args = ap.parse_args()
    common, dcache, icache = read_cfg(args.config)
    validate(common, dcache, icache)
    ok = write_or_check(args.cpp_out, gen_cpp(common, dcache, icache), args.check)
    ok = write_or_check(args.scala_out, gen_scala(common, dcache, icache), args.check) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
