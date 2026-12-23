'use strict';
// How a controller feels (padfeel.go): dead zones, full tilt, calibration, the triggers' point, vibration. The pictures show
// what the engine reads from the controller, which is what a game gets.

const PadLive = {
  // Calls fn about 30 times a second with the controller's state while el is on the page.
  watch(key, el, fn) {
    let bad = 0;
    const tick = async () => {
      if (!el.isConnected) return;
      let v = null;
      try { v = await api('/api/controllers/live', { body: { key } }); bad = 0; } catch { bad++; }
      if (!el.isConnected) return;
      if (v || bad > 3) fn(v && v.connected ? v : null);
      setTimeout(tick, bad ? 500 : 33);
    };
    setTimeout(tick, 60);
  },
  // Two sticks and two triggers: the small ring is the stick as it is, the dot what games get.
  view() {
    const stick = i => {
      const dead = h('i', { class: 'pf-dead' }), raw = h('i', { class: 'pf-raw' }), dot = h('i', { class: 'pf-dot' }), out = h('small', {}, ' ');
      const el = h('div', { class: 'pf-stick' }, h('div', { class: 'pf-round' }, dead, raw, dot), h('span', {}, i ? 'Right stick' : 'Left stick'), out);
      return { el, dead, raw, dot, out };
    };
    const trigger = () => { const fill = h('i', {}), mark = h('b', {}); return { el: h('div', { class: 'pf-trigger' }, fill, mark), fill, mark }; };
    const s = [stick(0), stick(1)], t = [trigger(), trigger()];
    const note = h('p', { class: 'note' }, 'Reading the controller…');
    const el = h('div', {}, h('div', { class: 'pf' }, t[0].el, s[0].el, s[1].el, t[1].el), note);
    const at = (e, x, y) => { e.style.transform = `translate(${(x * 3).toFixed(2)}em,${(-y * 3).toFixed(2)}em)`; };
    return {
      el,
      show(v, f) {
        note.textContent = v ? 'Ring: the stick itself. Dot: what games get.' : 'This controller is not connected.';
        s.forEach((q, i) => {
          q.dead.style.width = q.dead.style.height = `${(f.sticks[i].inner * 6).toFixed(2)}em`;
          const x = v ? v.sticks[i * 2] : 0, y = v ? v.sticks[i * 2 + 1] : 0;
          at(q.raw, v ? v.raw[i * 2] : 0, v ? v.raw[i * 2 + 1] : 0);
          at(q.dot, x, y);
          q.out.textContent = v ? `${Math.round(Math.hypot(x, y) * 100)}%` : '–';
        });
        t.forEach((q, i) => {
          q.mark.style.bottom = `${f.trigger * 100}%`;
          q.fill.style.height = `${v ? v.triggers[i] * 100 : 0}%`;
          q.el.classList.toggle('on', !!v && v.triggers[i] > f.trigger);
        });
      },
    };
  },
};

function padFeelSheet(p, standard) {
  const copy = f => JSON.parse(JSON.stringify(f));
  let f = copy(p.feel || standard);
  const name = p.nickname || p.label || p.name;
  const pct = v => `${Math.round(v * 100)}%`;
  const save = async next => {
    try { const kp = await api('/api/controllers/feel', { body: { key: p.key, feel: next } }); p.feel = kp.feel || null; f = copy(p.feel || standard); return true; }
    catch (e) { await alertDlg('Could not save', e.message); f = copy(p.feel || standard); return false; }
  };
  sheet(`${name}: sticks and vibration`, (body, layer, rebuild) => {
    const view = PadLive.view();
    view.el.className = 'pf-top';
    body.append(view.el);
    PadLive.watch(p.key, view.el, v => view.show(v, f));
    const range = (label, min, max, get, set, sub) => rowRange(label, { min, max, step: 1, value: Math.round(get() * 100), fmt: v => v + '%', sub, onChange: async (v, commit) => { set(v / 100); if (commit) await save(f); } });
    ['Left stick', 'Right stick'].forEach((label, i) => {
      const s = f.sticks[i];
      body.append(h('h3', {}, label));
      body.append(range('Dead zone', 0, 40, () => f.sticks[i].inner, v => { f.sticks[i].inner = v; }, 'How far the stick moves before a game notices. Raise it when something moves by itself.'));
      body.append(range('Full tilt at', 60, 100, () => f.sticks[i].outer, v => { f.sticks[i].outer = v; }, 'Lower it when you cannot run at full speed.'));
      body.append(infoRow('Calibration', s.centre ? 'Yours' : 'Automatic', s.centre ? '' : 'NEXUS learns where the stick rests while you play.'));
    });
    body.append(rowButton('Calibrate the sticks', { sub: 'For sticks that drift or do not go all the way.', onClick: async () => {
      const got = await calibrateSticks(p, f);
      if (!got) return;
      got.forEach((c, i) => Object.assign(f.sticks[i], c));
      if (await save(f)) toast('Calibration saved', I.check);
      rebuild();
    } }));
    body.append(h('h3', {}, 'Triggers and vibration'));
    body.append(range('Triggers press at', 5, 95, () => f.trigger, v => { f.trigger = v; }, 'The line in the picture above.'));
    body.append(range('Vibration', 0, 100, () => f.rumble, v => { f.rumble = v; }));
    body.append(rowButton('Try the vibration', { onClick: () => api('/api/controllers/live', { body: { key: p.key, buzz: true } }).catch(e => alertDlg('Could not try it', e.message)) }));
    if (p.feel) body.append(rowButton('Restore defaults', { danger: true, onClick: async () => { if (await save(null)) rebuild(); } }));
    body.append(h('p', { class: 'note' }, 'These settings belong to this controller and work in every game, also in one that is running.'));
  }, { onClose: () => Controllers.refreshList() });
}

// Two steps: where the sticks rest, then how far they go. Resolves to [{centre, low, high}, …], or null.
function calibrateSticks(p, f) {
  return new Promise(resolve => {
    const view = PadLive.view(), title = h('h2', {}, 'Let go of both sticks'), text = h('p', {}, 'Put your thumbs away and choose Next.');
    const next = h('button', { class: 'primary', 'data-nav': true }, 'Next'), cancel = h('button', { 'data-nav': true }, 'Cancel');
    const box = h('div', { class: 'dialog', role: 'dialog' }, h('div', { class: 'd-body' }, title, text, view.el), h('div', { class: 'd-actions', 'data-row': 'strict' }, cancel, next));
    let step = 'rest', rest = [], centre = null, low = [0, 0, 0, 0], high = [0, 0, 0, 0], done = false;
    const plain = { ...f, sticks: f.sticks.map(() => ({ inner: 0, outer: 1 })) };
    const finish = v => { if (done) return; done = true; S.sticksBusy = false; layer.close(); resolve(v); };
    const layer = openLayer(box, { onBack: () => finish(null), initial: next });
    S.sticksBusy = true; // the sticks do not move the selection meanwhile (the D-pad does)
    const far = () => [0, 1, 2, 3].every(k => high[k] - centre[k] > 0.5 && centre[k] - low[k] > 0.5);
    cancel.addEventListener('click', () => finish(null));
    next.addEventListener('click', () => {
      if (step === 'rest') { step = 'hold'; rest = []; title.textContent = 'Do not touch the sticks'; text.textContent = 'Measuring…'; next.disabled = true; return; }
      if (step === 'turn' && far()) finish([0, 1].map(i => ({ centre: centre.slice(i * 2, i * 2 + 2), low: low.slice(i * 2, i * 2 + 2), high: high.slice(i * 2, i * 2 + 2) })));
    });
    PadLive.watch(p.key, view.el, v => {
      if (v) v.sticks = v.raw;
      view.show(v, plain);
      if (!v) return;
      if (step === 'hold') {
        rest.push(v.raw);
        if (rest.length < 25) return;
        const moved = [0, 1, 2, 3].some(k => { const a = rest.map(r => r[k]); return Math.max(...a) - Math.min(...a) > 0.1 || Math.abs(a[0]) > 0.45; });
        next.disabled = false;
        if (moved) { step = 'rest'; title.textContent = 'A stick moved'; text.textContent = 'Let go of both sticks and choose Next.'; return; }
        centre = [0, 1, 2, 3].map(k => rest.reduce((a, r) => a + r[k], 0) / rest.length);
        low = centre.slice(); high = centre.slice();
        step = 'turn'; title.textContent = 'Turn both sticks along their edges'; text.textContent = 'Two or three slow rounds, all the way out.';
        next.textContent = 'Done'; next.classList.add('disabled');
      } else if (step === 'turn') {
        for (let k = 0; k < 4; k++) { low[k] = Math.min(low[k], v.raw[k]); high[k] = Math.max(high[k], v.raw[k]); }
        next.classList.toggle('disabled', !far());
      }
    });
  });
}
