/* ui_side.js — the UI-class WS counterparty for the live E2E
 * (scripts/live_e2e). This is deliberately the VERIFIED-GOOD reference
 * implementation: the deployed client repo's own crypto
 * (lib/crypto.js, E2E-proven last session) over a sub-protocol
 * authenticated socket (browser convention, §4). The C61 engine under
 * test is the OTHER socket class (Authorization header, product code).
 *
 * Script: open -> wait for the engine's post-connect status frame and
 * its ring event (both decrypted with K_c2u), then send ui->clock
 * status(away), exit_proof (correct occ), and a stale-ts replay frame.
 * Evidence lines are written to stdout (run.sh redirects to
 * /tmp/live_e2e_ui.log); the C harness greps them.
 *
 * Secrets arrive via env (never committed): LIVE_E2E_INVITE,
 * LIVE_E2E_PASSWORD, LIVE_E2E_CRYPTO (path to the client crypto lib).
 */
'use strict';
const fs = require('fs');
const C = require(process.env.LIVE_E2E_CRYPTO ||
                 '/home/z/projects/draft-25f4fb95-08f5-40b0-864e-42ef863de9f6/repos/client/lib/crypto.js');

const API = 'wss://api.sh-clock.workers.dev/ws';
// per-run row id (the C harness passes it; see live_e2e.c)
const ALM = process.env.LIVE_E2E_ALM || 'alm:live-e2e-1';
const DATE = '2026-12-29';
const invite = JSON.parse(fs.readFileSync(process.env.LIVE_E2E_INVITE, 'utf8'));
const PASSWORD = process.env.LIVE_E2E_PASSWORD;

const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const now = () => Math.floor(Date.now() / 1000);

(async () => {
  // unlock via the invite (the exact web-client path, §8.6)
  const salt = new Uint8Array(invite.salt.match(/../g).map((h) => parseInt(h, 16)));
  const kek = await C.deriveKekFromPassword(PASSWORD, salt, invite.kdf_params);
  const aes1 = await C.unwrapAes1(kek, Buffer.from(invite.wrapped, 'base64'));
  const keys = await C.deriveSubkeys(aes1);
  const hex = (u8) => Array.from(u8, (b) => b.toString(16).padStart(2, '0')).join('');
  if (hex(keys.AUTH_UI) !== invite.auth_ui) {
    console.log('authui_mismatch');
    process.exit(1);
  }
  console.log('authui_ok');

  const ui = new WebSocket(API, ['clock.v5.' + invite.auth_ui]);
  ui.binaryType = 'arraybuffer';
  const opened = new Promise((res, rej) => {
    ui.onopen = res;
    ui.onerror = (e) => rej(new Error('ui socket failed: ' + (e.message || 'error')));
  });
  const t = setTimeout(() => {
    console.log('ui_open_timeout');
    process.exit(1);
  }, 10000);
  await opened;
  clearTimeout(t);
  console.log('ui_open ok');

  let ringSeen = false;
  let statusSeen = false;
  ui.onmessage = async (e) => {
    let dec;
    try {
      dec = await C.parseWsFrame(keys.K_c2u, new Uint8Array(e.data), now());
    } catch (err) {
      console.log('ui_rx_drop ' + err.message);
      return;
    }
    if (dec.kind === C.WS_KIND.STATUS && dec.plaintext.src === 'clock' && !statusSeen) {
      statusSeen = true;
      console.log('status_frame ' + dec.plaintext.src +
                  ' state=' + JSON.stringify(dec.plaintext.state));
    }
    if (dec.kind === C.WS_KIND.EVENT && dec.plaintext.event === 'ring' && !ringSeen) {
      ringSeen = true;
      const p = dec.plaintext;
      console.log('ring_frame ' + p.alm + ' ' + p.date + ' ' + p.occ);
      const want = await C.deriveOcc(keys.K_c2u, p.alm, p.date);
      console.log(p.occ === want ? 'ring_occ_ok' : 'ring_occ_MISMATCH');
    }
  };

  // wait (bounded) for the engine's ring — it proves both the relay
  // and the K_c2u interop in one shot
  const dl = Date.now() + 15000;
  while (!ringSeen && Date.now() < dl) await wait(200);
  if (!ringSeen) console.log('ring_missing');

  // ui -> clock: presence verdict (§10 status)
  ui.send(await C.buildWsFrame(keys.K_c2u, C.WS_KIND.STATUS,
                               { src: 'ui', state: 'away' }, now()));
  console.log('sent_away ok');
  await wait(1000);

  // ui -> clock: exit_proof with the correct occ (§10/§11)
  const occ = await C.deriveOcc(keys.K_c2u, ALM, DATE);
  ui.send(await C.buildWsFrame(keys.K_c2u, C.WS_KIND.EVENT,
                               { event: 'exit_proof', alm: ALM, date: DATE, occ }, now()));
  console.log('sent_proof ok');
  await wait(1000);

  // replay probe: stale ts — the DO window (and the engine's own §10
  // window) must both refuse it
  ui.send(await C.buildWsFrame(keys.K_c2u, C.WS_KIND.STATUS,
                               { src: 'ui', state: 'present' }, now() - 400));
  console.log('sent_stale ok');
  await wait(1200);

  console.log('done');
  ui.close();
  process.exit(ringSeen ? 0 : 1);
})().catch((e) => {
  console.log('ui_fail ' + e.message);
  console.log('done');
  process.exit(1);
});
