/*
 * GDFU v1, the firmware's codec against the protocol's own contract.
 *
 *   node web/test/gdfu.test.mjs
 *
 * updater/src/gdfu_frame.c is compiled on the host and driven through
 * web/test/harness/gdfu-frame.c. Nothing here asks the codec to agree with
 * itself: every expectation comes from fixtures/gdfu-contract.json, which is
 * read out of the GDFU bootloader's sources (its `_source` says exactly where)
 * — the published test vectors, the packet and NACK enums, the board IDs, the
 * profile frequencies and the TX power range.
 *
 * Why each part is worth a check:
 *
 *  - **The vectors.** A big-endian header with a little-endian START payload
 *    inside it is precisely the shape that gets one field byte-swapped, and
 *    the bootloader answers a bad frame with silence, not a NACK — the frame
 *    fails its CRC and is dropped. On air that is indistinguishable from
 *    "out of range".
 *  - **The enums.** Bare integers on the wire. A renumbered NACK still
 *    decodes; it is just reported as the wrong failure.
 *  - **Board IDs.** They become target *names* ("GDFU xiao_nrf52840_ble
 *    1A2B3C4D"), and the operator's ble_firmware_mapping rules match on those
 *    names — so a wrong table entry flashes the wrong firmware at a board.
 *  - **Profiles.** A wrong frequency is two radios that never hear each other.
 *
 * `profiles` is held against gdfu.c (which has Zephyr headers and cannot be
 * compiled here) by reading the switch out of it.
 */
import { readFileSync, mkdtempSync, existsSync } from "node:fs";
import { execFileSync } from "node:child_process";
import { tmpdir } from "node:os";
import { fileURLToPath } from "node:url";
import { dirname, resolve, join } from "node:path";

const WEB = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const SRC = resolve(WEB, "..", "updater", "src");
const C = JSON.parse(readFileSync(join(WEB, "test", "fixtures", "gdfu-contract.json"), "utf8"));

let bad = 0;
const t = (name, ok, extra = "") => {
  console.log(`${ok ? "  ok  " : "  FAIL"} ${name}${extra ? `  [${extra}]` : ""}`);
  if (!ok) bad++;
};

/* zlib's CRC-32, written out so the negative cases below can be re-sealed:
 * a frame with a bad magic and a *bad CRC* would be refused for the CRC and
 * prove nothing about the magic check. */
const CRC_TABLE = Array.from({ length: 256 }, (_, n) => {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  return c >>> 0;
});
const crc32 = (b) => {
  let c = 0xffffffff;
  for (const x of b) c = CRC_TABLE[(c ^ x) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
};
const fromHex = (h) => Uint8Array.from(h.match(/../g).map((x) => parseInt(x, 16)));
const toHex = (b) => [...b].map((x) => x.toString(16).padStart(2, "0")).join("").toUpperCase();
const reseal = (b) => {
  const out = b.slice();
  new DataView(out.buffer).setUint32(out.length - 4, crc32(out.subarray(0, out.length - 4)));
  return out;
};

/* --- the profile table in gdfu.c --------------------------------------- */
{
  const src = readFileSync(join(SRC, "gdfu.c"), "utf8");
  const sw = /uint32_t gdfu_profile_hz\(uint8_t profile\)\s*\{([\s\S]*?)\n\}/.exec(src)?.[1] ?? "";
  const hdr = readFileSync(join(SRC, "gdfu_frame.h"), "utf8");
  const ids = Object.fromEntries(
    [...hdr.matchAll(/#define (GDFU_PROFILE_\d+)\s+(\d+)u/g)].map((m) => [m[1], Number(m[2])]));
  const got = Object.fromEntries(
    [...sw.matchAll(/case (GDFU_PROFILE_\d+):\s*return (\d+)u/g)]
      .map((m) => [String(ids[m[1]]), Number(m[2])]));
  t("gdfu_profile_hz() gives each profile the contract's frequency",
    JSON.stringify(got) === JSON.stringify(C.profiles), JSON.stringify(got));
  /* config.c accepts exactly the contract's profile ids — a key that took 4
   * would put the radio on 0 Hz. */
  const cfg = readFileSync(join(SRC, "config.c"), "utf8");
  const ks = Object.keys(C.profiles).map(Number);
  t("config.c accepts exactly the contract's profiles",
    new RegExp(`n >= ${Math.min(...ks)} && n <= ${Math.max(...ks)}\\) c->gdfu_profile`).test(cfg));
  t("config.c's TX power range is the target's own",
    new RegExp(`n >= ${C.tx_power.min} && n <= ${C.tx_power.max}\\) c->gdfu_tx_power`).test(cfg));
  t("config.c defaults gdfu_tx_power to the protocol's default",
    new RegExp(`c->gdfu_tx_power\\s*=\\s*${C.tx_power.default};`).test(cfg));
}

/* --- the cancel latch -----------------------------------------------------
 *
 * gdfu_cancel() is called on *every* runner stop, whichever transport was
 * running, and it latches. Every entry point that starts GDFU work must clear
 * it, or the first Stop of a boot fails every later GDFU run at once as
 * "stopped by request". It shipped that way for pinned runs: the scanner's
 * Flash button, which never calls arm(). Found on hardware. */
{
  const tp = readFileSync(join(SRC, "transport_gdfu.c"), "utf8");
  const body = (fn) => {
    const i = tp.search(new RegExp(`^static [^(\\n]*\\b${fn}\\(`, "m"));
    const j = tp.indexOf("\n}\n", i);
    return i < 0 ? "" : tp.slice(i, j);
  };
  t("arm() clears the cancel latch", /gdfu_cancel_clear\(\)/.test(body("gdfu_arm")));
  t("a pinned find clears it too — it never goes through arm()",
    /if \(pinned\) \{\s*gdfu_cancel_clear\(\);/.test(body("gdfu_find")));
  t("...and before its first look at the latch",
    body("gdfu_find").indexOf("gdfu_cancel_clear") <
    body("gdfu_find").indexOf("gdfu_cancelled()"));
  /* And run() must NOT: a Stop landing between find and run has set it on
   * purpose, and clearing it there would start a session nobody wants. */
  t("run() leaves it alone, so a Stop between find and run still holds",
    body("gdfu_run").length > 0 && !/gdfu_cancel_clear\(\)/.test(body("gdfu_run")));
}

/* --- the compiled codec ------------------------------------------------- */
let cc = null;
for (const candidate of ["cc", "gcc", "clang"]) {
  try { execFileSync(candidate, ["--version"], { stdio: "ignore" }); cc = candidate; break; }
  catch { /* next */ }
}

if (!cc || !existsSync(join(SRC, "gdfu_frame.c"))) {
  console.log("  skip  no C compiler or no gdfu_frame.c; the GDFU codec is not exercised");
} else {
  const dir = mkdtempSync(join(tmpdir(), "gdfu-"));
  const bin = join(dir, "t");
  let compiled = false;
  try {
    execFileSync(cc, ["-O1", "-Wall", "-Werror", "-I", SRC, "-o", bin,
                      join(WEB, "test", "harness", "gdfu-frame.c"),
                      join(SRC, "gdfu_frame.c")], { stdio: "pipe" });
    compiled = true;
  } catch (e) {
    t("gdfu_frame.c compiles on the host with -Wall -Werror", false,
      (e.stderr?.toString() || e.message).slice(0, 400));
  }

  if (compiled) {
    const run = (lines) =>
      execFileSync(bin, { input: lines.join("\n") + "\n" }).toString().trim().split("\n");

    /* Constants and enums, one batch. */
    const consts = Object.fromEntries(run(["const"]).filter((l) => l.includes("="))
      .map((l) => l.split("=")).map(([k, v]) => [k, Number(v)]));
    for (const [k, v] of Object.entries({ ...C.constants, ...C.packet_types, ...C.nack_codes })) {
      t(`${k} = ${v}`, consts[k] === v, `ours ${consts[k]}`);
    }
    t("TX power bounds match the target's", consts.GDFU_TX_POWER_MIN === C.tx_power.min &&
      consts.GDFU_TX_POWER_MAX === C.tx_power.max);

    /* The published vectors. */
    const ERR = { CRC: -consts["-GDFU_DECODE_CRC"] };
    for (const v of C.frames) {
      const [rc] = run([`dec ${v.hex}`])[0].split(" ");
      if (v.valid) {
        t(`vector ${v.name} decodes`, Number(rc) === 0, rc);
      } else {
        t(`vector ${v.name} is refused for ${v.error}`, Number(rc) === ERR[v.error],
          `rc ${rc}`);
      }
    }

    /* The valid vector, field by field, and back again byte-exact. Its
     * fields are chosen by the protocol's authors to be distinct per byte,
     * so a swapped or mis-offset field cannot coincide with the right one. */
    const good = C.frames.find((f) => f.valid);
    const [rc, type, profile, flags, target, session, seq, off, len, payload] =
      run([`dec ${good.hex}`])[0].split(" ");
    t("the valid vector's fields decode as written",
      rc === "0" && type === "4" && profile === "1" && flags === "0" &&
      target === "01020304" && session === "0102030405060708" &&
      seq === "0A0B0C0D" && off === "10111213" && len === "2" && payload === "AABB",
      [type, profile, target, session, seq, off, len, payload].join(" "));
    t("encoding those fields reproduces the vector byte for byte",
      run(["enc 4 1 0 0x01020304 0x0102030405060708 0x0A0B0C0D 0x10111213 AABB"])[0] === good.hex);

    /* Each refusal reason on its own: re-sealed so only one thing is wrong. */
    const g = fromHex(good.hex);
    const mut = (fn) => { const b = g.slice(); fn(b); return toHex(reseal(b)); };
    const rcOf = (hex) => Number(run([`dec ${hex}`])[0].split(" ")[0]);
    t("a bad magic is refused as MAGIC",
      rcOf(mut((b) => { b[0] = 0x48; })) === -consts["-GDFU_DECODE_MAGIC"]);
    t("version 2 is refused as VERSION",
      rcOf(mut((b) => { b[4] = 2; })) === -consts["-GDFU_DECODE_VERSION"]);
    t("a nonzero flags byte is refused as FLAGS",
      rcOf(mut((b) => { b[7] = 1; })) === -consts["-GDFU_DECODE_FLAGS"]);
    t("a declared length that disagrees with the bytes is refused as LENGTH",
      rcOf(mut((b) => { b[29] = 3; })) === -consts["-GDFU_DECODE_LENGTH"]);
    t("anything under header + CRC is refused as SHORT",
      rcOf(good.hex.slice(0, 2 * 33)) === -consts["-GDFU_DECODE_SHORT"]);

    /* Encode refuses what decode would refuse. */
    t("a 193-byte payload is not encoded",
      run([`enc 4 1 0 1 1 1 0 ${"AB".repeat(193)}`])[0].startsWith("ERR"));
    t("a 192-byte payload is, and decodes back",
      rcOf(run([`enc 4 1 0 1 1 1 0 ${"AB".repeat(192)}`])[0]) === 0);

    /* START: Nordic's dfu_start_packet_t, little-endian inside a big-endian
     * frame — the one place the byte order flips. */
    t("START payload is mode, 3 pad, then LE sizes",
      run(["start 4 0x11223344 0x55667788 0x0A0B0C0D"])[0] ===
        "04000000" + "44332211" + "88776655" + "0D0C0B0A");

    /* DATA chunks: whole frames, then the tail rounded up to a word. */
    const [c0, c1, c2, c3, c4] = run(["chunk 0", "chunk 1", "chunk 192", "chunk 193", "chunk 1000"]);
    t("chunk lengths: 0, 4, 192, 192, 192", [c0, c1, c2, c3, c4].join() === "0,4,192,192,192",
      [c0, c1, c2, c3, c4].join());
    t("every chunk length is a multiple of 4",
      run(Array.from({ length: 200 }, (_, i) => `chunk ${i}`)).every((x) => Number(x) % 4 === 0));

    /* The START deadline grows with the erase, and never drops below the
     * reference proxy's flat 15 s. */
    const [s0, s1] = run(["startto 0", "startto 811008"]);
    t("START waits at least 15 s", Number(s0) >= 15000, s0);
    t("...and longer for a maximum-size image (~198 pages at ~85 ms)",
      Number(s1) > 198 * 85, s1);

    /* Board table, both directions. */
    for (const [id, name] of Object.entries(C.boards)) {
      t(`board ${id} is ${name}`, run([`board ${id}`])[0] === name);
    }
    t("board 0 (unknown) has no name", run(["board 0"])[0] === "-");
    const maxId = Math.max(...Object.keys(C.boards).map(Number));
    t("a newer board ID than the contract's is unnamed, not guessed",
      run([`board ${maxId + 1}`])[0] === "-");

    /* Names and pins: what the mapping rules and the scanner see. */
    t("target name is 'GDFU <board> <ID>'",
      run(["name 6 0x1A2B3C4D"])[0] === "GDFU xiao_nrf52840_ble 1A2B3C4D");
    t("an unknown board still gets a stable name",
      run(["name 99 0x1A2B3C4D"])[0] === "GDFU board99 1A2B3C4D");
    t("the name has no ':' — a mapping rule splits on the first one",
      !run(["name 5 0xDEADBEEF"])[0].includes(":"));
    t("a pin round-trips", run(["pinfmt 0x1A2B3C4D"])[0] === "gdfu:1A2B3C4D" &&
      run(["pin gdfu:1A2B3C4D"])[0] === "0 1A2B3C4D");
    t("pins are case-insensitive in the hex", run(["pin gdfu:1a2b3c4d"])[0] === "0 1A2B3C4D");
    /* A Bluetooth address or a BSSID must not parse as a GDFU pin: the runner
     * offers one pin to every transport and takes the first that claims it. */
    for (const other of ["E9:52:9F:23:87:4A (random)", "AA:BB:CC:DD:EE:FF",
                         "1A2B3C4D", "gdfu:", "gdfu:1A2B3C4", "gdfu:1A2B3C4D5",
                         "gdfu:1A2B3C4G"]) {
      t(`'${other}' is not a GDFU pin`, Number(run([`pin ${other}`])[0].split(" ")[0]) !== 0);
    }
  }
}

console.log(bad ? `\n${bad} FAILURES` : "\nall gdfu tests passed");
process.exit(bad ? 1 : 0);
