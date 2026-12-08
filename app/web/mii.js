// Miis (mii.go): each user's own Miis, in the Switch's Mii format, written to the engine's Mii
// database when that user starts a game. NEXUS has no Mii editor of its own: Miis are made and
// changed in the Switch's own Mii Maker, which comes from the firmware the user added. This page
// opens it, imports a Mii database and lists the user's Miis.
const MiiUI = {
  // Settings › Users › a user › Miis…
  async page(profileId) {
    const pr = S.profiles.find(p => p.id === profileId);
    return sheet(`Miis — ${pr?.name || ''}`, async (body, layer, rebuild) => {
      this.layer = layer;
      let d;
      try { d = await api(`/api/profiles/${profileId}/miis`); } catch (e) { body.append(h('p', { class: 'note' }, e.message)); return; }
      this.meta = d;
      const c = d.collection;
      body.append(h('p', { class: 'note' }, `The Mii Maker is the Switch’s own, from the firmware you added to NEXUS: it opens inside this window, and when you finish in it the Miis there become ${pr?.name}’s Miis.`));
      body.append(h('p', { class: 'note' }, `${pr?.name}’s own Miis, in the Switch’s Mii format. When ${pr?.name} starts a game, NEXUS puts these into the game’s Mii list, the default first, so games that use Miis get them.`));
      const acts = h('div', { class: 'sd-actions', 'data-row': 'strict' });
      const add = (label, fn) => { const b = h('button', { class: 'btn', 'data-nav': true }, label); b.addEventListener('click', fn); acts.append(b); };
      add('Open the Mii Maker', async () => {
        // the Switch's own Mii Maker from your firmware: the real editor with 3D Miis. It opens inside
        // the NEXUS window with NEXUS's loading screen, and finishing in it brings you back here.
        try {
          const st = await api(`/api/profiles/${profileId}/miis/maker`, { body: {} });
          MiiUI.makerFor = profileId; this.layer?.close?.();
          Launch.open({ key: 'mii-maker', title: 'Mii Maker' }, S.emuLatest?.mode === 'applet' ? S.emuLatest : { ...(st || {}), running: true, phase: 'starting', stage: 'preparing', mode: 'applet' }, false);
          toast(`Choose Done in the Mii Maker to come back here. ${S.settings.emulator?.homeKey || 'Shift+H'} opens NEXUS Home.`, I.info || I.check, 6000);
        }
        catch (e) { alertDlg(e.message, e.detail || ''); }
      });
      add('Import Mii database…', async () => {
        const v = await dialog({ title: 'Import Miis', text: 'Add the Miis of a Mii database (MiiDatabase.dat) to this user. Miis the user already has are not added twice.', buttons: [{ label: 'Cancel', value: null }, ...(d.engineHasDatabase ? [{ label: 'From this device’s games', value: 'engine' }] : []), { label: 'Choose a file…', value: 'file', primary: true }], cancelValue: null });
        if (!v) return;
        try {
          let r;
          if (v === 'engine') r = await api(`/api/profiles/${profileId}/miis/import?from=engine`, { body: {} });
          else { const f = await pickFile('.dat,application/octet-stream'); if (!f) return; r = await api(`/api/profiles/${profileId}/miis/import`, { body: f }); }
          toast(`${r.added} Mii${r.added === 1 ? '' : 's'} added${r.skipped ? `, ${r.skipped} not usable` : ''}`, I.check, 3500); rebuild();
        } catch (e) { alertDlg('Not imported', e.message); }
      });
      body.append(acts);
      if (!c.miis.length) { body.append(h('div', { class: 'sd-empty' }, h('b', {}, 'No Miis yet'), h('span', {}, 'Open the Mii Maker to make one, or import the Miis games made on this device.'))); return; }
      const list = h('div', { class: 'mii-list' });
      for (const m of c.miis) {
        const isDefault = m.id === c.default;
        const b = h('button', { class: 'mii-row' + (isDefault ? ' default' : ''), 'data-nav': true }, h('b', {}, m.name), isDefault ? h('small', {}, 'Default') : '');
        b.addEventListener('click', () => this.actions(profileId, m, isDefault, rebuild));
        list.append(b);
      }
      body.append(list);
      body.append(h('p', { class: 'note' }, `${c.miis.length} of ${d.max}.`));
    });
  },

  async actions(profileId, m, isDefault, rebuild) {
    const v = await dialog({ title: m.name, buttons: [{ label: 'Close', value: null }, { label: 'Delete…', value: 'delete', danger: true }, ...(isDefault ? [] : [{ label: 'Make default', value: 'default', primary: true }])], cancelValue: null });
    if (v === 'default') { try { await api(`/api/profiles/${profileId}/miis/default`, { body: { id: m.id } }); toast(`${m.name} is the default Mii`, I.check); rebuild(); } catch (e) { alertDlg('Not changed', e.message); } }
    if (v === 'delete' && await confirmDlg(`Delete ${m.name}?`, `${m.name} is removed from this user’s Miis and from the game Mii list the next time this user starts a game. This cannot be undone.`, 'Delete', true)) {
      try { await api(`/api/profiles/${profileId}/miis/delete`, { body: { id: m.id } }); toast('Deleted', I.check); rebuild(); } catch (e) { alertDlg('Not deleted', e.message); }
    }
  },
};
