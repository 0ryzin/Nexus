// Keyboard and mouse (kbm.go, engine patch 0055): PC-style controls for every game. Settings ›
// Keyboard & mouse: the global profile and named profiles (a game can use one, in its Game
// Settings › Controls), the mouse camera and every binding, with conflicts shown. Works with a
// controller too: every binding can be chosen from a list.
const KbmUI = {
  name: '', // the profile being edited: '' = global
  data: null,
  // browser key codes (KeyboardEvent.code) → SDL key names (sdl_scancodes.go)
  CODE: {
    Space: 'Space', Enter: 'Return', Escape: 'Escape', Tab: 'Tab', Backspace: 'Backspace', CapsLock: 'CapsLock',
    ShiftLeft: 'Left Shift', ShiftRight: 'Right Shift', ControlLeft: 'Left Ctrl', ControlRight: 'Right Ctrl', AltLeft: 'Left Alt', AltRight: 'Right Alt',
    MetaLeft: 'Left GUI', MetaRight: 'Right GUI', ArrowUp: 'Up', ArrowDown: 'Down', ArrowLeft: 'Left', ArrowRight: 'Right',
    Insert: 'Insert', Delete: 'Delete', Home: 'Home', End: 'End', PageUp: 'PageUp', PageDown: 'PageDown',
    Minus: '-', Equal: '=', BracketLeft: '[', BracketRight: ']', Semicolon: ';', Quote: "'", Backquote: '`', Comma: ',', Period: '.', Slash: '/', Backslash: '\\',
    NumpadEnter: 'Keypad Enter', NumpadAdd: 'Keypad +', NumpadSubtract: 'Keypad -', NumpadMultiply: 'Keypad *', NumpadDivide: 'Keypad /', NumpadDecimal: 'Keypad .',
  },
  keyName(e) {
    if (this.CODE[e.code]) return this.CODE[e.code];
    let m;
    if ((m = /^Key([A-Z])$/.exec(e.code))) return m[1];
    if ((m = /^Digit(\d)$/.exec(e.code))) return m[1];
    if ((m = /^Numpad(\d)$/.exec(e.code))) return 'Keypad ' + m[1];
    if (/^F\d{1,2}$/.test(e.code)) return e.code;
    return '';
  },
  MOUSE: { left: 'Left click', right: 'Right click', middle: 'Middle click', back: 'Mouse back', forward: 'Mouse forward' },
  label(input) {
    if (!input) return 'Not set';
    const [k, v] = input.split(/:(.*)/);
    if (k === 'key') return this.prettyKey(v.toLowerCase());
    if (k === 'mouse') return this.MOUSE[v] || v;
    if (k === 'wheel') return v === 'up' ? 'Wheel up' : 'Wheel down';
    return input;
  },
  profile() { return this.name ? this.data.profiles[this.name] : this.data.global; },

  async save(p, extra = {}) {
    try { this.data = await api('/api/kbm', { body: { name: this.name, profile: p, ...extra } }); return true; }
    catch (e) { alertDlg('Not saved', e.message); return false; }
  },

  // waits for a key, a mouse button or the wheel; or a choice from the list (controller)
  capture(actLabel) {
    return new Promise(resolve => {
      let done = false;
      const finish = v => { if (done) return; done = true; cleanup(); layer.close(); resolve(v); };
      const onKey = e => {
        e.preventDefault(); e.stopPropagation();
        const n = this.keyName(e);
        if (n) finish('key:' + n);
      };
      const onMouse = e => {
        if (e.target.closest('.kbm-capture button')) return;
        e.preventDefault(); e.stopPropagation();
        finish('mouse:' + (['left', 'middle', 'right', 'back', 'forward'][e.button] || 'left'));
      };
      const onWheel = e => { e.preventDefault(); finish(e.deltaY < 0 ? 'wheel:up' : 'wheel:down'); };
      const cleanup = () => { window.removeEventListener('keydown', onKey, true); pad.removeEventListener('mousedown', onMouse, true); pad.removeEventListener('wheel', onWheel); };
      const pad = h('div', { class: 'kbm-pad' }, h('b', {}, 'Press a key, click a mouse button or turn the wheel'), h('small', {}, 'here, for ' + actLabel));
      const list = h('button', { class: 'btn', 'data-nav': true }, 'Choose from a list…');
      const none = h('button', { class: 'btn', 'data-nav': true }, 'Not set');
      const cancel = h('button', { class: 'btn', 'data-nav': true }, 'Cancel');
      list.addEventListener('click', async () => {
        cleanup();
        const items = [...Object.entries(this.MOUSE).map(([v, l]) => ({ v: 'mouse:' + v, l })), { v: 'wheel:up', l: 'Wheel up' }, { v: 'wheel:down', l: 'Wheel down' },
          ...this.data.keys.map(k => ({ v: 'key:' + this.prettyKey(k), l: this.prettyKey(k) }))];
        const v = await listPick(actLabel, items);
        finish(v === undefined || v === null ? undefined : v);
      });
      none.addEventListener('click', () => finish(''));
      cancel.addEventListener('click', () => finish(undefined));
      const box = h('div', { class: 'dialog kbm-capture' }, h('h2', {}, actLabel), pad, h('div', { class: 'sd-actions', 'data-row': 'strict' }, list, none, cancel));
      const layer = openLayer(box, { name: 'kbm-capture', initial: list, onBack: () => finish(undefined) });
      window.addEventListener('keydown', onKey, true);
      pad.addEventListener('mousedown', onMouse, true);
      pad.addEventListener('wheel', onWheel, { passive: false });
      pad.addEventListener('contextmenu', e => e.preventDefault());
    });
  },
  // SDL's names are kept in lower case by NEXUS; show them as SDL writes them
  prettyKey(k) {
    const named = Object.values(this.CODE).find(x => x.toLowerCase() === k);
    if (named) return named;
    if (/^f\d+$/.test(k)) return k.toUpperCase();
    if (/^keypad /.test(k)) return 'Keypad ' + k.slice(7);
    return k.length === 1 ? k.toUpperCase() : k.replace(/\b\w/g, c => c.toUpperCase());
  },

  async panel(p) {
    try { this.data = await api('/api/kbm'); } catch (e) { p.append(h('p', { class: 'note warn' }, e.message)); return; }
    if (this.name && !this.data.profiles[this.name]) this.name = '';
    const d = this.data, pr = this.profile();
    p.append(h('h2', {}, 'Keyboard & mouse'), h('p', { class: 'note' },
      'PC-style controls for every game: the keys and mouse buttons below press the Switch controller’s buttons, W A S D move, and the mouse turns the camera. ' +
      'The mouse camera works as the right stick does in each game (it is not a game’s own aiming), so how fast it turns can differ from game to game. Esc or holding Alt frees the mouse; a click takes it back. ' +
      'When the cursor is free it touches the screen, for games and menus that take touch.'));
    // profiles
    const names = Object.keys(d.profiles).sort();
    // each user plays with their own choice (0.9.10); a game's own choice still wins
    if (S.profile?.id) p.append(rowChoice(`Used by ${S.profile.name}`, [{ v: '', l: 'Global (all users)' }, ...names.map(n => ({ v: n, l: n }))], S.profile.kbmProfile || '', async v => {
      try { S.profile = await api(`/api/profiles/${S.profile.id}`, { method: 'PATCH', body: { kbmProfile: v } }); rebuildPanel(); } catch (e) { alertDlg('Not saved', e.message); }
    }, 'The profile this user plays with when a game does not choose one. Other users keep theirs.'));
    p.append(rowChoice('Profile', [{ v: '', l: 'Global (all games)' }, ...names.map(n => ({ v: n, l: n }))], this.name, v => { this.name = v; rebuildPanel(); },
      this.name ? 'A game uses this profile when you choose it in its Game Settings › Controls.' : 'Every game uses this unless its Game Settings choose another profile.'));
    const acts = h('div', { class: 'sd-actions', 'data-row': 'strict' });
    const act = (l, fn) => { const b = h('button', { class: 'btn', 'data-nav': true }, l); b.addEventListener('click', fn); acts.append(b); };
    act('New profile…', async () => {
      const n = await dialog({ title: 'New keyboard and mouse profile', text: 'It starts as a copy of the profile shown now.', input: { value: '', max: 40 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Create', value: true, primary: true }] });
      if (!n || !n.trim()) return;
      if (d.profiles[n.trim()]) { alertDlg('Name in use', 'There is a profile with that name already.'); return; }
      const copy = JSON.parse(JSON.stringify(pr)); this.name = n.trim();
      if (await this.save(copy)) rebuildPanel();
    });
    if (this.name) {
      act('Rename…', async () => {
        const n = await dialog({ title: 'Rename profile', input: { value: this.name, max: 40 }, buttons: [{ label: 'Cancel', value: null }, { label: 'Save', value: true, primary: true }] });
        if (!n || !n.trim() || n.trim() === this.name) return;
        if (await this.save(pr, { rename: n.trim() })) { this.name = n.trim(); rebuildPanel(); }
      });
      act('Delete…', async () => {
        if (!await confirmDlg(`Delete ${this.name}?`, 'Games that use it go back to the global profile.', 'Delete', true)) return;
        try { this.data = await api('/api/kbm/delete', { body: { name: this.name } }); this.name = ''; rebuildPanel(); } catch (e) { alertDlg('Not deleted', e.message); }
      });
    }
    act('Export…', async () => {
      const text = JSON.stringify({ nexusKeyboardMouse: 1, name: this.name || 'Global', profile: pr }, null, 1);
      try { await navigator.clipboard.writeText(text); toast('Profile copied: paste it into a file or a message', I.check, 4000); }
      catch { alertDlg('Profile', text); }
    });
    act('Import…', async () => {
      const f = await pickFile('.json,application/json'); if (!f) return;
      try {
        const j = JSON.parse(await f.text()); const prof = j.profile || j;
        if (!prof.bindings) throw new Error('This is not a NEXUS keyboard and mouse profile.');
        if (!await confirmDlg('Import this profile?', `It replaces ${this.name || 'the global profile'}.`, 'Import')) return;
        if (await this.save(prof)) { toast('Imported', I.check); rebuildPanel(); }
      } catch (e) { alertDlg('Not imported', e.message); }
    });
    p.append(acts);

    // mouse
    const set = async patch => { if (await this.save({ ...pr, ...patch })) rebuildPanel(); };
    p.append(h('h3', {}, 'Mouse'));
    p.append(rowToggle('Mouse camera', pr.mouseCamera, v => set({ mouseCamera: v }), 'The mouse turns the camera (the right stick). Off: the camera keys below do.'));
    if (pr.mouseCamera) {
      const BTN = { right: 'Right button', middle: 'Middle button', back: 'Back side button', forward: 'Forward side button' };
      p.append(rowChoice('Mouse look', [{ v: 'always', l: 'Always (Esc or Alt frees the mouse)' }, { v: 'toggle', l: 'Toggle with a key' }, { v: 'hold', l: 'While holding a mouse button' }], pr.look, v => set({ look: v })));
      if (pr.look === 'hold') p.append(rowChoice('Camera button', Object.entries(BTN).map(([v, l]) => ({ v, l })), pr.lookButton || 'right', v => set({ lookButton: v }), 'The mouse button you hold to turn the camera. The cursor is released when you let go.'));
      if (pr.look === 'toggle') p.append(rowChoice('Camera key', ['F8', 'F7', 'F9', 'F10', 'Home', 'Insert'].map(v => ({ v, l: v })), pr.toggleKey || 'F8', v => set({ toggleKey: v }), 'Press it to take or free the mouse.'));
      p.append(rowRange('Horizontal sensitivity', { min: 1, max: 100, step: 1, value: pr.sensX, onChange: (v, commit) => { if (commit) set({ sensX: v }); } }));
      p.append(rowRange('Vertical sensitivity', { min: 1, max: 100, step: 1, value: pr.sensY, onChange: (v, commit) => { if (commit) set({ sensY: v }); } }));
      p.append(rowToggle('Invert horizontal', pr.invertX, v => set({ invertX: v })));
      p.append(rowToggle('Invert vertical', pr.invertY, v => set({ invertY: v })));
      p.append(rowToggle('Camera smoothing', pr.smoothing > 0, v => set({ smoothing: v ? 18 : 0 }), 'On: the camera eases to a stop after the mouse does. Off: it follows the mouse exactly and stops with it.'));
      if (pr.smoothing > 0) p.append(rowRange('Smoothing amount', { min: 1, max: 100, step: 1, value: pr.smoothing, onChange: (v, commit) => { if (commit) set({ smoothing: v }); }, sub: 'How quickly the camera stops after the mouse does. Higher: it stops sooner.' }));
      const fireChoices = [{ v: '', l: 'Off (left button keeps its control)' }, ...d.actions.filter(a => a.id.startsWith('button_') && !/stick/.test(a.id)).map(a => ({ v: a.id, l: a.label }))];
      p.append(h('h3', {}, 'Aim layer'));
      p.append(rowChoice('Left button while aiming', fireChoices, pr.aimFire || '', v => set({ aimFire: v }), 'Hold the aim button below and the left button presses this control instead (melee on left click, aim on right click, fire the bow on left while aiming). Choose Off for games that do not need it; the control must be on a key or a side button.'));
      if (pr.aimFire) p.append(rowChoice('Aim button', Object.entries(BTN).map(([v, l]) => ({ v, l })), pr.aimButton || 'right', v => set({ aimButton: v })));
    }
    p.append(rowToggle('Mouse as a pointer', pr.pointer, v => set({ pointer: v }), 'While the cursor is free, a click touches the screen (games and menus that take touch).'));
    p.append(rowToggle('Keyboard and mouse as Player 1 with controllers', pr.player1, v => set({ player1: v }), 'On: controllers play from Player 2. Off: a connected controller is Player 1 and the keyboard is used when none is.'));

    // conflicts
    const conf = d.conflicts[this.name] || [];
    const clash = new Set(conf.map(c => c.input));
    if (conf.length) p.append(h('p', { class: 'note warn' }, 'Used twice: ' + conf.map(c => `${this.label(c.input)} (${[...c.actions, c.nexus && 'NEXUS: ' + c.nexus].filter(Boolean).join(', ')})`).join('; ') + '. Change one of them.'));

    // bindings
    let group = '';
    for (const a of d.actions) {
      if (pr.mouseCamera && a.id.startsWith('cam_')) continue;
      if (a.group !== group) { group = a.group; p.append(h('h3', {}, group)); }
      const input = pr.bindings[a.id] || '';
      const r = rowButton(a.label, { value: this.label(input), sub: clash.has(input) && input ? 'Used twice' : '', onClick: async () => {
        const v = await this.capture(a.label);
        if (v === undefined) return;
        if (await this.save({ ...pr, bindings: { ...pr.bindings, [a.id]: v } })) rebuildPanel();
      } });
      if (clash.has(input) && input) r.classList.add('warn');
      p.append(r);
    }
    p.append(h('h3', {}, ''));
    p.append(rowButton('Restore default controls', { danger: true, sub: 'W A S D, the mouse camera and the bindings above go back to NEXUS’s defaults.', onClick: async () => {
      if (await confirmDlg('Restore default controls?', `${this.name || 'The global profile'} goes back to NEXUS’s keyboard and mouse defaults.`, 'Restore', true)) { if (await this.save(JSON.parse(JSON.stringify(d.defaults)))) rebuildPanel(); }
    } }));
    p.append(h('p', { class: 'note' }, 'NEXUS keeps these keys while you play: ' + Object.entries(d.shortcuts).map(([k, v]) => `${k} (${v})`).join(', ') + '. A controller and the keyboard can be used together: the keyboard is Player 1 when no controller is, or always with the option above.'));
  },

  // Game Settings › Controls: which profile this game uses
  async gameRow(body, g) {
    let d; try { d = await api('/api/kbm'); } catch { return; }
    const names = Object.keys(d.profiles).sort();
    const cur = g.kbmProfile || '';
    body.append(rowChoice('Keyboard and mouse profile', [{ v: '', l: 'Global' }, ...names.map(n => ({ v: n, l: n }))], names.includes(cur) ? cur : '',
      async v => { try { await api(`/api/games/${encodeURIComponent(g.key)}/kbm`, { body: { profile: v } }); g.kbmProfile = v; toast('Saved for this game', I.check); } catch (e) { alertDlg('Not saved', e.message); } },
      names.length ? 'The keyboard and mouse controls this game uses (Settings › Keyboard & mouse).' : 'Make a profile in Settings › Keyboard & mouse to give this game its own controls.'));
  },
};
