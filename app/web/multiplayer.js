// NEXUS Multiplayer (multiplayer.go, docs/MULTIPLAYER.md): host or join a session, find sessions on
// the local network, join by invite code or address. Every player runs the game on their own PC with
// their own copy; NEXUS only connects the sessions. Works with a controller: rows and dialogs.
const MP = {
  timer: null, last: '', layer: null, st: null,

  async show() {
    this.last = '';
    try { this.st = await api('/api/multiplayer'); } catch (e) { this.st = { error: e.message, failed: true }; }
    // the sheet builds synchronously (focus lands on its first row); updates come from poll()
    this.layer = sheet('Multiplayer', (body, layer, rebuild) => {
      const st = this.st;
      if (!st || st.failed) { body.append(h('p', { class: 'note' }, (st && st.error) || 'Multiplayer is not available.')); return; }
      this.draw(body, st, rebuild);
    }, { onClose: () => this.stop() });
    this.poll();
  },

  async refresh() {
    try { this.st = await api('/api/multiplayer'); } catch (e) { this.st = { error: e.message, failed: true }; }
    this.last = '';
    this.layer?.rebuild?.();
  },

  stop() { clearInterval(this.timer); this.timer = null; },

  poll() {
    this.stop();
    let busy = false;
    this.timer = setInterval(async () => {
      if (busy) return;
      if (!this.layer || this.layer.root?._closed) { this.stop(); return; }
      busy = true;
      try {
        const st = await api('/api/multiplayer');
        if (st.role === 'none') api('/api/multiplayer/scan', { body: {} }).catch(() => { });
        const sig = JSON.stringify([st.role, st.state, st.error, st.members, st.session, st.discovered?.map(d => [d.id, d.players, d.compat])]);
        if (sig !== this.last) { this.last = sig; this.st = st; this.layer.rebuild?.(); }
      } catch { }
      busy = false;
    }, 1500);
  },

  gamesWithTitleId() { return (S.games || []).filter(g => g.titleId && !g.hidden); },

  badge(s) {
    const c = { ok: 'Ready', missing: 'You do not have this game', version: 'Different version', unknown: 'Game unknown' }[s.compat] || '';
    const q = s.latencyMs >= 0 ? ` · ${s.latencyMs} ms (${s.quality})` : '';
    return c + q;
  },

  draw(body, st, rebuild) {
    if (!st.engine) {
      body.append(h('p', { class: 'note' }, 'This engine build has no multiplayer support. Update the NEXUS Engine in System Settings, then come back.'));
      return;
    }
    if (st.error && st.role === 'none') body.append(h('div', { class: 'sd-empty' }, h('b', {}, 'Could not connect'), h('span', {}, st.error)));
    if (st.role === 'none') this.idle(body, st, rebuild); else this.active(body, st, rebuild);
    body.append(rowButton('Multiplayer settings…', { sub: 'Nickname, port, public-address lookup, relay servers', onClick: () => this.settings(st, rebuild), disabled: st.role !== 'none' }));
  },

  idle(body, st, rebuild) {
    body.append(h('p', { class: 'note' }, 'Each player runs the game on their own PC with their own copy, and the same version. NEXUS connects the sessions; only games that support local wireless play can use it. NEXUS cannot promise a given game works. Nothing is sent anywhere until you host or join.'));
    body.append(rowButton('Host a session…', { sub: 'Open a session others on your network, or friends with an invite code, can join', onClick: () => this.host(rebuild) }));
    const head = h('h3', { class: 'set-sub' }, st.scanning ? 'Sessions on this network (looking…)' : 'Sessions on this network');
    body.append(head);
    if (!st.discovered.length) body.append(h('p', { class: 'note' }, 'No sessions found yet. This list updates by itself while this screen is open. Sessions on other networks need an invite code or address.'));
    for (const s of st.discovered) {
      body.append(rowButton(`${s.name} — ${s.title || 'unknown game'}`, {
        sub: `${s.host} · ${s.players}/${s.max} players${s.locked ? ' · password' : ''} · ${this.badge(s)}${s.compatMsg ? ' · ' + s.compatMsg : ''}`,
        value: s.compat === 'ok' ? 'Join' : '', disabled: s.compat === 'missing' || s.compat === 'version',
        onClick: () => this.join({ sessionId: s.id }, s.locked, rebuild),
      }));
      api('/api/multiplayer/latency', { body: { id: s.id } }).catch(() => { });
    }
    body.append(rowButton('Join with an invite code…', { sub: 'For friends on another network', onClick: () => this.inviteJoin(rebuild) }));
    body.append(rowButton('Join by address…', { sub: 'The host’s address and port, if you were given them', onClick: () => this.addressJoin(rebuild) }));
  },

  async host(rebuild) {
    const games = this.gamesWithTitleId();
    if (!games.length) { alertDlg('No games', 'Add games to your library first.'); return; }
    const key = await listPick('Game to play together', games.map(g => ({ v: g.key, l: g.title })), games[0].key);
    if (key === undefined) return;
    const g = games.find(x => x.key === key);
    const name = await dialog({ title: 'Session name', text: 'What should others see?', input: { value: `${g.title} session`, max: 60 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Next', value: true, primary: true }], cancelValue: null });
    if (name === null) return;
    const pw = await dialog({ title: 'Password (optional)', text: 'Leave empty for an open session. The password is sent only to people who join, never announced.', input: { value: '', max: 64 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Open session', value: true, primary: true }], cancelValue: null });
    if (pw === null) return;
    const visible = await confirmDlg('Show it on this network?', 'Other NEXUS on your local network will list this session. Choose No to share it only by invite code.', 'Show it');
    try {
      await api('/api/multiplayer/host', { body: { name: name.trim(), gameKey: key, password: pw, visible, nickname: this.nick() } });
      toast('Session open', I.check);
    } catch (e) { alertDlg('Could not open the session', e.message); }
    await this.refresh();
  },

  nick() { return S.profile?.name || ''; },

  async join(opts, locked, rebuild) {
    let password = '';
    if (locked) {
      password = await dialog({ title: 'Password', text: 'This session needs a password.', input: { value: '', max: 64 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Join', value: true, primary: true }], cancelValue: null });
      if (password === null) return;
    }
    try { await api('/api/multiplayer/join', { body: { ...opts, password, nickname: this.nick() } }); }
    catch (e) { alertDlg('Could not join', e.message); }
    await this.refresh();
  },

  async inviteJoin(rebuild) {
    const code = await dialog({ title: 'Invite code', text: 'Paste the code you were sent.', input: { value: '', max: 600 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Check', value: true, primary: true }], cancelValue: null });
    if (!code) return;
    let s;
    try { s = await api('/api/multiplayer/invite/check', { body: { invite: code } }); } catch (e) { alertDlg('Invite code', e.message); return; }
    if (s.compat === 'missing' || s.compat === 'version') { alertDlg(s.name || 'Session', s.compatMsg); return; }
    if (!await confirmDlg(`Join ${s.name || 'this session'}?`, `${s.title || 'Game unknown'}${s.version ? ' (version ' + s.version + ')' : ''}. ${s.compatMsg || ''} You will connect to ${s.address}.`, 'Join')) return;
    this.join({ invite: code }, s.locked, rebuild);
  },

  async addressJoin(rebuild) {
    const a = await dialog({ title: 'Host address', text: 'Address, or address:port (the default port is 24872).', input: { value: '', max: 260 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Join', value: true, primary: true }], cancelValue: null });
    if (!a) return;
    const pw = await dialog({ title: 'Password', text: 'Leave empty if the session has none.', input: { value: '', max: 64 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Join', value: true, primary: true }], cancelValue: null });
    if (pw === null) return;
    try { await api('/api/multiplayer/join', { body: { address: a.trim(), password: pw, nickname: this.nick() } }); }
    catch (e) { alertDlg('Could not join', e.message); }
    await this.refresh();
  },

  active(body, st, rebuild) {
    const s = st.session || {};
    const state = { joining: 'Connecting…', connected: 'Connected', reconnecting: 'Connection lost — reconnecting…', error: 'Not connected' }[st.state] || st.state;
    body.append(h('div', { class: 'sd-empty' }, h('b', {}, `${s.name || 'Session'} — ${st.role === 'host' ? 'you are hosting' : 'you joined'}`), h('span', {}, `${s.title || ''} · ${state} · ${s.players || st.members.length}/${s.max || '?'} players${this.badge(s) ? ' · ' + this.badge(s) : ''}`)));
    if (s.compatMsg) body.append(h('p', { class: 'note' }, s.compatMsg));
    body.append(h('h3', { class: 'set-sub' }, 'Players'));
    for (const m of st.members) body.append(h('div', { class: 'row' }, h('span', { class: 'rl' }, h('span', {}, `Player ${m.player}${m.player === 1 ? ' (host)' : ''} — ${m.nickname}${m.you ? ' (you)' : ''}`), h('small', {}, m.playing ? `In ${m.game}` : 'Waiting'))));
    if (s.gameKey && st.state === 'connected') body.append(rowButton(`Start ${s.title}`, { sub: 'Everyone starts the game on their own PC, then uses the game’s local wireless or multiplayer menu', onClick: () => { this.stop(); this.layer?.close?.(); launchGame(s.gameKey); } }));
    if (st.role === 'host') {
      body.append(rowButton('Make an invite code…', { sub: 'For friends outside your network', onClick: () => this.invite(st) }));
    }
    body.append(rowButton(st.role === 'host' ? 'Close the session' : 'Leave the session', { danger: true, onClick: async () => { await api('/api/multiplayer/leave', { body: {} }); await this.refresh(); } }));
  },

  async invite(st) {
    let addr = '';
    if (st.settings.stun) {
      try { addr = (await api('/api/multiplayer/public', { body: {} })).address; } catch (e) { toast(e.message, I.info, 4000); }
    }
    const a = await dialog({ title: 'Address friends can reach', text: 'Your public address (what a “what is my IP” site shows), or the address of your VPN/relay. The host’s router must forward UDP port ' + (st.settings.port || 24872) + ' to this PC. A friend on the same network does not need an invite: they will see the session.', input: { value: addr, max: 260 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Make code', value: true, primary: true }], cancelValue: null });
    if (!a) return;
    try {
      const r = await api('/api/multiplayer/invite', { body: { address: a.trim(), hours: 24 } });
      await dialog({ title: 'Invite code (valid 24 hours)', text: 'Send this to your friend. It holds the address and game but not the password.', pre: r.invite, buttons: [{ label: 'Copy', value: 'copy', primary: true }, { label: 'Close', value: null }], cancelValue: null }).then(v => { if (v === 'copy') navigator.clipboard?.writeText(r.invite).then(() => toast('Copied', I.check)).catch(() => { }); });
    } catch (e) { alertDlg('Invite', e.message); }
  },

  async settings(st, rebuild) {
    sheet('Multiplayer settings', (body, layer, rb) => {
      const s = this._set || (this._set = { ...st.settings });
      const save = async () => { try { this._set = await api('/api/multiplayer/settings', { method: 'PUT', body: this._set }); } catch (e) { alertDlg('Not saved', e.message); } };
      body.append(rowButton('Nickname', { sub: 'Shown to other players. Empty uses your user name.', value: s.nickname || '(user name)', onClick: async () => { const v = await dialog({ title: 'Nickname', input: { value: s.nickname || '', max: 32 }, buttons: [{ label: 'Cancel', value: null }, { label: 'OK', value: true, primary: true }], cancelValue: null }); if (v !== null) { s.nickname = v; await save(); rb(); } } }));
      body.append(rowButton('Port', { sub: 'UDP port a hosted session uses (1024–65535). Forward it on your router for remote friends.', value: String(s.port), onClick: async () => { const v = await dialog({ title: 'Port', input: { value: String(s.port), max: 5 }, buttons: [{ label: 'Cancel', value: null }, { label: 'OK', value: true, primary: true }], cancelValue: null }); if (v !== null) { s.port = parseInt(v, 10) || 24872; await save(); rb(); } } }));
      body.append(rowToggle('Reconnect automatically', s.autoReconnect, async v => { s.autoReconnect = v; await save(); }, 'Tries three times if the connection drops.'));
      body.append(rowToggle('Allow the public-address lookup (STUN)', s.stun, async v => { s.stun = v; await save(); }, `Off by default. When on, ${s.stunServer} learns this PC’s public address when you make an invite code.`));
      body.append(h('p', { class: 'note' }, 'NEXUS includes no relay or paid service. If direct connections do not work for your friends (some home networks block them), one of you can run a room server (the engine’s lichii-room) on a VPS or a machine with a forwarded port and everyone joins that address. See docs/MULTIPLAYER.md.'));
    }, { onClose: () => { this._set = null; this.refresh(); } });
  },
};
