// Runs the real server and checks the behaviour the mod depends on.
'use strict';
const { spawn } = require('child_process');
const assert = require('assert');
const PORT = 18765, base = `http://127.0.0.1:${PORT}`;
const srv = spawn(process.execPath, [__dirname + '/server.js'], { env: { ...process.env, PORT, POLL_MS: 500 }, stdio: ['ignore', 'pipe', 'inherit'] });

const post = async (path, body, me) => {
  const r = await fetch(base + path, { method: 'POST', body: JSON.stringify(body), headers: me ? { 'x-room': me.code, 'x-token': me.token } : {} });
  return { status: r.status, body: await r.json() };
};
const poll = async (me, since, pv) => {
  const r = await fetch(`${base}/poll?since=${since}&pv=${pv}`, { headers: { 'x-room': me.code, 'x-token': me.token } });
  return r.json();
};

(async () => {
  await new Promise(r => srv.stdout.once('data', r));
  const a = (await post('/create', { v: 1, name: 'Ann' })).body;
  assert.match(a.code, /^[A-Z2-9]{8}$/);
  await post('/push', { n: 1, ops: [['u1.1', '1,1,2,15,3,15'], ['h:kA6', '3']] }, a);
  await post('/push', { n: 1, ops: [['u1.1', 'RETRY MUST BE IGNORED']] }, a);

  assert.equal((await post('/join', { v: 1, code: 'NOPE' })).status, 404);
  assert.equal((await post('/join', { v: 99, code: a.code })).status, 426);
  const b = (await post('/join', { v: 1, code: a.code.toLowerCase(), name: 'Bob' })).body;
  assert.deepEqual(b.items, [['u1.1', '1,1,2,15,3,15'], ['h:kA6', '3']]);
  assert.notEqual(a.id, b.id);

  // own edits come back as a receipt, in the shared order
  await post('/push', { n: 1, ops: [['u1.1', null]] }, b);
  await post('/push', { n: 2, ops: [['u1.2', 'x']], cur: [5, 6] }, a);
  const pa = await poll(a, 0, 0);
  assert.deepEqual(pa.events, [{ from: a.id, n: 1 }, { from: b.id, ops: [['u1.1', null]] }, { from: a.id, n: 2 }]);
  assert.equal(pa.peers[0].name, 'Bob');

  // a waiting poll wakes up as soon as something happens
  let pb = await poll(b, b.seq, b.pv);
  while (pb.seq < 3) pb = await poll(b, pb.seq, pb.pv);
  const t = Date.now(), waiting = poll(b, pb.seq, pb.pv);
  await new Promise(r => setTimeout(r, 100));
  await post('/push', { n: 3, ops: [['u1.3', 'y']] }, a);
  assert.deepEqual((await waiting).events[0].ops, [['u1.3', 'y']]);
  assert.ok(Date.now() - t < 400);

  // quiet poll times out politely; bad token refused; far-behind client gets a full copy
  const quiet = await poll(b, 4, (await poll(b, 3, 0)).pv);
  assert.deepEqual(quiet.events, []);
  assert.equal((await post('/push', { n: 9, ops: [] }, { code: a.code, token: 'bad' })).status, 401);
  const big = 'z'.repeat(50000);
  for (let i = 0; i < 12; i++) await post('/push', { n: 10 + i, ops: Array.from({ length: 30 }, (_, j) => ['big' + j, big]) }, a);
  const far = await poll(b, 1, 0);
  assert.equal(far.resync, true);
  assert.equal(far.items.length, 33);

  assert.equal((await post('/push', { n: 50, ops: [['k', 5]] }, a)).status, 400);
  await post('/leave', {}, a);
  assert.equal((await poll(b, far.seq, far.pv)).peers.length, 0);
  console.log('server: all checks passed');
})().then(() => srv.kill(), e => { console.error(e); srv.kill(); process.exitCode = 1; });
