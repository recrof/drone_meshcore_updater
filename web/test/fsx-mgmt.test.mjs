/*
 * The fsx_mgmt command table, checked against the client's copy of it.
 * No dependencies — run with:  node web/test/fsx-mgmt.test.mjs
 *
 * This file exists for one failure mode, and it is the quiet kind. The command
 * IDs are written down twice: `enum` in updater/src/fsx_mgmt.h and `FSX_ID` in
 * web/js/lib/smp-client.js. Nothing at run time reconciles them. Renumber one
 * side and the client does not fail to connect, does not log an error, and does
 * not get a wrong answer — it sends `statvfs` and the device runs `move`, or it
 * sends a command the device never registered and waits out the 15 s timeout.
 *
 * Adding STOP_DFU as ID 6 is what made this worth writing: it was the first
 * time a command was added to both files in one change, which is exactly when
 * a mismatch is easiest to introduce and hardest to notice.
 */
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, resolve, join } from "node:path";
import { FSX_ID, GRP, APP_ID, GDFU_APP_ID, foreignAppReason }
  from "../js/lib/smp-client.js";

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");
const header = readFileSync(join(ROOT, "updater/src/fsx_mgmt.h"), "utf8");
const source = readFileSync(join(ROOT, "updater/src/fsx_mgmt.c"), "utf8");

let bad = 0;
const t = (name, cond, extra = "") => {
  console.log(`${cond ? "  ok  " : "  FAIL"} ${name}${cond ? "" : "  " + extra}`);
  if (!cond) bad++;
};

/* --- the enum, as the firmware declares it ------------------------------ */

const fw = {};
for (const m of header.matchAll(/FSX_MGMT_ID_([A-Z_]+)\s*=\s*(\d+)\s*,/g)) {
  fw[m[1]] = Number(m[2]);
}

t("firmware declares at least the six original commands",
  Object.keys(fw).length >= 6, `found ${Object.keys(fw).length}`);

/* --- both sides name the same commands ---------------------------------- */

const fwNames = Object.keys(fw).sort();
const jsNames = Object.keys(FSX_ID).sort();
t("client and firmware declare the same command names",
  JSON.stringify(fwNames) === JSON.stringify(jsNames),
  `firmware=[${fwNames}] client=[${jsNames}]`);

/* --- ...at the same numbers --------------------------------------------- */

for (const name of fwNames) {
  t(`FSX_MGMT_ID_${name} = ${fw[name]} on both sides`,
    FSX_ID[name] === fw[name], `client has ${FSX_ID[name]}`);
}

/* --- no duplicate IDs on either side ------------------------------------ */

const fwIds = Object.values(fw);
t("firmware IDs are unique", new Set(fwIds).size === fwIds.length, fwIds.join(","));
const jsIds = Object.values(FSX_ID);
t("client IDs are unique", new Set(jsIds).size === jsIds.length, jsIds.join(","));

/* --- every declared command is actually registered ----------------------
 *
 * The handler table is sparse-indexed by ID, so an enum entry with no
 * corresponding [FSX_MGMT_ID_X] = { ... } row is a command the client can send
 * and the device will answer MGMT_ERR_ENOTSUP to. Catching that here is the
 * difference between a failing test and a 15 s client timeout. */

for (const name of fwNames) {
  t(`FSX_MGMT_ID_${name} has a handler registered`,
    new RegExp(`\\[FSX_MGMT_ID_${name}\\]\\s*=`).test(source));
}

/* Each row must supply at least one of read/write, or it is registered and
 * still unusable. */
for (const m of source.matchAll(/\[FSX_MGMT_ID_([A-Z_]+)\]\s*=\s*\{([^}]*)\}/g)) {
  const body = m[2];
  const hasRead = /\.mh_read\s*=\s*(?!NULL)\w+/.test(body);
  const hasWrite = /\.mh_write\s*=\s*(?!NULL)\w+/.test(body);
  t(`FSX_MGMT_ID_${m[1]} supplies a read or a write handler`, hasRead || hasWrite);
}

/* --- the group ID -------------------------------------------------------
 *
 * The firmware writes it as a symbol, not a number:
 *
 *     #define FSX_MGMT_GROUP_ID MGMT_GROUP_ID_PERUSER
 *
 * so checking it against the client's literal 64 means resolving the symbol.
 * Zephyr's header is the authority, but it only exists after `west update` —
 * and the CI job that runs these tests is a bare checkout with no west
 * workspace. So the strong check runs when the tree is there and is skipped,
 * loudly, when it is not. The weak check runs everywhere. */

t("firmware defines FSX_MGMT_GROUP_ID as MGMT_GROUP_ID_PERUSER",
  /#define\s+FSX_MGMT_GROUP_ID\s+MGMT_GROUP_ID_PERUSER/.test(header));

const ZEPHYR_DEFS = join(ROOT, "zephyr/include/zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h");
let peruser = null;
try {
  const m = readFileSync(ZEPHYR_DEFS, "utf8")
    .match(/MGMT_GROUP_ID_PERUSER\s*=\s*(\d+)/);
  if (m) peruser = Number(m[1]);
} catch { /* no west workspace — see above */ }

if (peruser === null) {
  console.log("  skip  MGMT_GROUP_ID_PERUSER lookup (no zephyr/ tree; run after `west update`)");
  t("client's GRP.FSX is the documented PERUSER base", GRP.FSX === 64, `is ${GRP.FSX}`);
} else {
  t(`MGMT_GROUP_ID_PERUSER (${peruser}) matches the client's GRP.FSX`,
    peruser === GRP.FSX, `client has ${GRP.FSX}`);
}

/* --- the registration log line counts, rather than stating, the total ----
 *
 * It used to read "(6 cmds)" as a literal and would have gone on saying so
 * after a seventh was added. */
t("the registration log line derives the command count",
  /ARRAY_SIZE\(fsx_handlers\)/.test(source));

/* --- app identity: each client refuses the other project's devices -------
 *
 * GDFU Updater (the fork) uses the same SMP service, the same board names and
 * this same command group, with other transports. CAPS carries `app`; this
 * client drops a device whose `app` is another project's, and keeps accepting
 * its own older firmware, which has no `app`. */
const appDefine = header.match(/#define\s+FSX_MGMT_APP_ID\s+"([^"]+)"/)?.[1];
t("firmware declares FSX_MGMT_APP_ID", !!appDefine);
t("FSX_MGMT_APP_ID matches the client's APP_ID", appDefine === APP_ID,
  `${appDefine} vs ${APP_ID}`);
t("the IDs of the two projects differ", APP_ID !== GDFU_APP_ID);
{
  const caps = source.match(/static int fsx_caps\([\s\S]*?\n}/)?.[0] ?? "";
  t("CAPS puts \"app\" = FSX_MGMT_APP_ID",
    /zcbor_tstr_put_lit\(zse, "app"\)\s*&&\s*zcbor_tstr_put_lit\(zse, FSX_MGMT_APP_ID\)/.test(caps));
}
t("own device accepted", foreignAppReason({ app: APP_ID, transports: 1 }) === null);
t("own older firmware (CAPS without app) accepted", foreignAppReason({ transports: 1 }) === null);
t("own oldest firmware (no CAPS) accepted", foreignAppReason(null) === null);
t("a GDFU Updater device is refused, with where to go",
  /GDFU Updater/.test(foreignAppReason({ app: GDFU_APP_ID, transports: 4 }) ?? "") &&
  /GDFU_updater/.test(foreignAppReason({ app: GDFU_APP_ID, transports: 4 }) ?? ""));
t("an unknown app is refused",
  typeof foreignAppReason({ app: "something-else" }) === "string");

/* The real connect(), with the radio stubbed: a refused device must be
 * disconnected and never marked connected, and nothing after the check (board
 * query, file listing) may run against it. */
{
  const storeMod = await import("../js/store.js");
  const { smp } = storeMod;
  const run = async (caps) => {
    const calls = [];
    smp.connect = async () => { calls.push("connect"); return "Wio Tracker L1 Updater"; };
    smp.fsxCaps = async () => {
      calls.push("caps");
      if (caps === null) throw new Error("no such command");
      return caps;
    };
    smp.disconnect = () => { calls.push("disconnect"); };
    smp.osBoard = async () => { calls.push("osBoard"); return "wio_tracker_l1/nrf52840"; };
    smp.startBatteryStatus = async () => true;
    smp.fsxList = async () => { calls.push("list"); return { entries: [] }; };
    smp.fsxStatvfs = async () => ({});
    await storeMod.connect();
    const was = storeMod.connected.value;
    storeMod.connected.value = false;   /* reset for the next case */
    return { calls, connected: was };
  };
  const fork = await run({ app: GDFU_APP_ID, transports: 4 });
  t("connect() to a GDFU Updater device disconnects it",
    fork.calls.includes("disconnect"), fork.calls.join(","));
  t("...is never marked connected", fork.connected === false);
  t("...and asks it nothing further",
    !fork.calls.includes("osBoard") && !fork.calls.includes("list"), fork.calls.join(","));
  const old = await run(null);
  t("connect() to own firmware without CAPS connects",
    old.connected === true && !old.calls.includes("disconnect"), old.calls.join(","));
  const own = await run({ app: APP_ID, transports: 1 });
  t("connect() to own current firmware connects",
    own.connected === true && !own.calls.includes("disconnect"), own.calls.join(","));
  const logs = storeMod.logLines.map((l) => l.msg).join("\n");
  t("the refusal reaches the status log", /refused .*GDFU Updater/.test(logs));
}

console.log(bad === 0 ? "\nall fsx-mgmt tests passed" : `\n${bad} FAILED`);
process.exit(bad === 0 ? 0 : 1);
