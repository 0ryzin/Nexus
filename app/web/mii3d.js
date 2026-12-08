// NEXUS 3D Mii (0.9.12): Miis drawn in 3D from their Switch Mii fields (CoreData, mii.go) with
// NEXUS's own models, made from simple shapes in this file. No Nintendo Mii part, texture or model
// is used, read or shipped: a Mii here looks like a NEXUS figure with the Mii's choices (face
// shape, skin, hairstyle and colour, eyes, eyebrows, nose, mouth, facial hair, glasses, mole,
// make-up, height, build, favourite colour), not like the console's Mii. Games still draw the real
// Mii from the same data.
//
// WebGL 1, no libraries. Mii3D.create(canvas) returns a viewer or null when WebGL is unavailable
// (the caller keeps the 2D drawing then).
const Mii3D = (() => {
  // ---------- small matrix helpers (column-major, as WebGL wants)
  const M = {
    ident: () => [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
    mul(a, b) {
      const o = new Array(16);
      for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) {
        let s = 0; for (let k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k]; o[c * 4 + r] = s;
      }
      return o;
    },
    persp(fov, asp, n, f) { const t = 1 / Math.tan(fov / 2); return [t / asp, 0, 0, 0, 0, t, 0, 0, 0, 0, (f + n) / (n - f), -1, 0, 0, 2 * f * n / (n - f), 0]; },
    trans: (x, y, z) => [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1],
    rotY(a) { const c = Math.cos(a), s = Math.sin(a); return [c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1]; },
    rotX(a) { const c = Math.cos(a), s = Math.sin(a); return [1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0, 0, 0, 0, 1]; },
  };

  // ---------- colours (the same approximations as the 2D drawing, mii.js)
  const hex = c => { const n = parseInt(c.slice(1), 16); return [(n >> 16 & 255) / 255, (n >> 8 & 255) / 255, (n & 255) / 255]; };

  // ---------- mesh building: arrays of position, normal, uv, colour
  class Mesh {
    constructor() { this.p = []; this.n = []; this.t = []; this.c = []; this.i = []; }
    vert(p, n, t, c) { this.p.push(...p); this.n.push(...n); this.t.push(...t); this.c.push(...c); return this.p.length / 3 - 1; }
  }
  // an ellipsoid, optionally reshaped per vertex (shape(x, y, z) -> [x, y, z]) and cut (keep(u, v, x, y, z))
  function ellipsoid(m, { cx = 0, cy = 0, cz = 0, rx = 1, ry = 1, rz = 1, color = [1, 1, 1], seg = 36, rings = 24, shape, keep, uv = false }) {
    const base = m.p.length / 3, grid = [];
    for (let r = 0; r <= rings; r++) {
      const v = r / rings, th = v * Math.PI, row = [];
      for (let s = 0; s <= seg; s++) {
        const u = s / seg, ph = u * 2 * Math.PI;
        let x = Math.sin(th) * Math.sin(ph), y = Math.cos(th), z = Math.sin(th) * Math.cos(ph);
        let q = [x * rx, y * ry, z * rz];
        if (shape) q = shape(q[0], q[1], q[2], x, y, z);
        row.push({ q, u, v, x, y, z, ok: !keep || keep(u, v, x, y, z) });
      }
      grid.push(row);
    }
    // normals from the shaped surface (finite differences)
    for (let r = 0; r <= rings; r++) for (let s = 0; s <= seg; s++) {
      const g = grid[r][s];
      const a = grid[Math.min(r + 1, rings)][s].q, b = grid[Math.max(r - 1, 0)][s].q;
      const c = grid[r][(s + 1) % (seg + 1)].q, d = grid[r][(s - 1 + seg + 1) % (seg + 1)].q;
      const du = [c[0] - d[0], c[1] - d[1], c[2] - d[2]], dv = [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
      let n = [du[1] * dv[2] - du[2] * dv[1], du[2] * dv[0] - du[0] * dv[2], du[0] * dv[1] - du[1] * dv[0]];
      let l = Math.hypot(...n);
      if (l < 1e-6) { n = [g.x, g.y, g.z]; l = 1; }
      n = n.map(x => x / l);
      if (n[0] * g.x + n[1] * g.y + n[2] * g.z < 0) n = n.map(x => -x); // outwards
      g.idx = m.vert([g.q[0] + cx, g.q[1] + cy, g.q[2] + cz], n, uv ? [g.u + 0.5, g.v] : [-1, -1], color); // the texture's middle on the front (u 0 = facing +z); wrapped per pixel (fract), so the join is at the back
    }
    for (let r = 0; r < rings; r++) for (let s = 0; s < seg; s++) {
      const a = grid[r][s], b = grid[r + 1][s], c = grid[r + 1][s + 1], d = grid[r][s + 1];
      if (a.ok && b.ok && c.ok && d.ok) m.i.push(a.idx, b.idx, c.idx, a.idx, c.idx, d.idx);
    }
    return base;
  }
  // a tube along a path of points (closed or not), radius rad
  function tube(m, pts, rad, color, closed = false, sides = 10) {
    const n = pts.length, rings = [];
    for (let k = 0; k < n; k++) {
      const p = pts[k], q = pts[closed ? (k + 1) % n : Math.min(k + 1, n - 1)], o = pts[closed ? (k - 1 + n) % n : Math.max(k - 1, 0)];
      let t = [q[0] - o[0], q[1] - o[1], q[2] - o[2]]; const tl = Math.hypot(...t) || 1; t = t.map(x => x / tl);
      let a = Math.abs(t[1]) < 0.9 ? [0, 1, 0] : [1, 0, 0];
      let b1 = [t[1] * a[2] - t[2] * a[1], t[2] * a[0] - t[0] * a[2], t[0] * a[1] - t[1] * a[0]]; const bl = Math.hypot(...b1); b1 = b1.map(x => x / bl);
      const b2 = [t[1] * b1[2] - t[2] * b1[1], t[2] * b1[0] - t[0] * b1[2], t[0] * b1[1] - t[1] * b1[0]];
      const ring = [];
      for (let s = 0; s < sides; s++) {
        const an = s / sides * 2 * Math.PI, nn = b1.map((x, i) => x * Math.cos(an) + b2[i] * Math.sin(an));
        ring.push(m.vert(p.map((x, i) => x + nn[i] * rad), nn, [-1, -1], color));
      }
      rings.push(ring);
    }
    const segs = closed ? n : n - 1;
    for (let k = 0; k < segs; k++) {
      const A = rings[k], B = rings[(k + 1) % n];
      for (let s = 0; s < sides; s++) { const s2 = (s + 1) % sides; m.i.push(A[s], B[s], B[s2], A[s], B[s2], A[s2]); }
    }
  }
  // a flat quad (glasses lenses)
  function disc(m, cx, cy, cz, rx, ry, color, seg = 24) {
    const c = m.vert([cx, cy, cz], [0, 0, 1], [-1, -1], color);
    const ring = [];
    for (let s = 0; s < seg; s++) { const a = s / seg * 2 * Math.PI; ring.push(m.vert([cx + Math.cos(a) * rx, cy + Math.sin(a) * ry, cz], [0, 0, 1], [-1, -1], color)); }
    for (let s = 0; s < seg; s++) m.i.push(c, ring[s], ring[(s + 1) % seg]);
  }

  // ---------- the Mii's look, from its fields
  // face shapes (NEXUS's own): [width, jaw narrowing, chin drop, cheek fullness]
  const FACES = [[1, .25, .05, 0], [1.02, .12, 0, .06], [1, .2, .03, .04], [.95, .2, .03, .03], [1.08, .1, 0, .08], [1.06, .05, 0, .1],
    [.94, .28, .06, 0], [1.04, .08, -.03, 0], [1, .15, .02, .02], [1.02, .3, .02, -.02], [1.04, .06, -.02, .06], [.96, .32, .04, -.02]];
  // hairstyles (NEXUS's own, ten shapes; the Switch's 132 numbers fall on them in turn)
  const HAIRSTYLES = ['short', 'side', 'bob', 'long', 'spiky', 'bun', 'ponytail', 'curly', 'buzz', 'bald'];
  const styleOf = f => HAIRSTYLES[(f.hairType ?? 0) % HAIRSTYLES.length];

  function faceTexture(f, U) {
    const S = 512, cv = document.createElement('canvas'); cv.width = cv.height = S;
    const g = cv.getContext('2d');
    const skin = U.SKIN[f.facelineColor] || U.SKIN[0];
    g.fillStyle = skin; g.fillRect(0, 0, S, S);
    // face coordinates: (fx, fy) in -1..1 around the front of the head -> texture
    const P = (fx, fy) => [S * (0.5 + fx * 0.13), S * (0.5 + fy * 0.2)];
    const sz = S * 0.13; // one face unit across
    const col = (list, v) => U.colorOf(list, v);
    // make-up and lines
    const mk = f.facelineMake | 0;
    if ([1, 2, 4, 5, 6, 7, 8].includes(mk)) {
      g.fillStyle = mk === 2 || mk === 5 ? 'rgba(220,110,90,.28)' : 'rgba(240,120,140,.3)';
      for (const d of [-1, 1]) { const [x, y] = P(d * 0.58, 0.28); g.beginPath(); g.ellipse(x, y, sz * 0.22, sz * 0.14, 0, 0, 7); g.fill(); }
    }
    if (mk === 9) { g.fillStyle = 'rgba(120,70,40,.55)'; for (let k = 0; k < 14; k++) { const [x, y] = P((k % 7 - 3) * 0.12 + (k > 6 ? .04 : 0), 0.18 + (k > 6 ? .08 : 0)); g.beginPath(); g.arc(x, y, 2.2, 0, 7); g.fill(); } }
    if (mk === 10 || mk === 11) { g.fillStyle = mk === 11 ? 'rgba(40,30,25,.35)' : 'rgba(40,30,25,.18)'; const [x, y] = P(0, 0.62); g.beginPath(); g.ellipse(x, y, sz * 0.75, sz * 0.5, 0, 0, 7); g.fill(); }
    const wr = f.facelineWrinkle | 0;
    if (wr) {
      g.strokeStyle = 'rgba(90,50,40,.35)'; g.lineWidth = 2;
      for (const d of [-1, 1]) { const [x, y] = P(d * 0.42, wr % 2 ? 0.12 : 0.42); g.beginPath(); g.arc(x, y, sz * 0.12, 0.2, 1.6); g.stroke(); }
    }
    // eyes
    const ey = (f.eyeY - 12) * 0.045 - 0.05, ex = 0.26 + f.eyeX * 0.05, es = 0.75 + f.eyeScale * 0.07;
    const eyeCol = col(U.EYE, f.eyeColor);
    for (const d of [-1, 1]) {
      const [x, y] = P(d * ex, ey);
      g.save(); g.translate(x, y); g.rotate(d * (f.eyeRotate - 4) * -0.06);
      const w = sz * 0.24 * es, hh = w * (1.15 - f.eyeAspect * 0.07);
      const kind = (f.eyeType | 0) % 6;
      if (kind === 5) { // closed, smiling
        g.strokeStyle = '#222'; g.lineWidth = 3; g.beginPath(); g.arc(0, hh * 0.3, w * 0.8, Math.PI * 1.1, Math.PI * 1.9); g.stroke();
      } else {
        g.fillStyle = '#fff'; g.beginPath(); g.ellipse(0, 0, w, hh, 0, 0, 7); g.fill();
        g.fillStyle = eyeCol; g.beginPath(); g.ellipse(0, hh * 0.05, w * 0.55, hh * 0.75, 0, 0, 7); g.fill();
        g.fillStyle = '#111'; g.beginPath(); g.ellipse(0, hh * 0.05, w * 0.25, hh * 0.38, 0, 0, 7); g.fill();
        g.fillStyle = 'rgba(255,255,255,.9)'; g.beginPath(); g.arc(-w * 0.18, -hh * 0.25, w * 0.13, 0, 7); g.fill();
        g.strokeStyle = '#2a1a14'; g.lineWidth = kind === 2 ? 4 : 2.5; g.beginPath(); g.ellipse(0, 0, w, hh, 0, Math.PI * 1.05, Math.PI * 1.95); g.stroke();
        if (kind === 3) { g.beginPath(); g.moveTo(-w * d * -1, -hh * 0.6); g.lineTo(w * 1.2 * d * -1, -hh); g.stroke(); } // lashes
      }
      g.restore();
    }
    // eyebrows
    const by = ey - 0.3 - (f.eyebrowY - 7) * 0.03, bx = 0.26 + f.eyebrowX * 0.05;
    g.fillStyle = col(U.HAIR, f.eyebrowColor);
    for (const d of [-1, 1]) {
      const [x, y] = P(d * bx, by);
      g.save(); g.translate(x, y); g.rotate(d * (f.eyebrowRotate - 6) * -0.07);
      const w = sz * 0.26 * (0.8 + f.eyebrowScale * 0.06), t = sz * 0.05 * (0.7 + f.eyebrowAspect * 0.12);
      const kind = (f.eyebrowType | 0) % 4;
      g.beginPath();
      if (kind === 1) { g.moveTo(-w, t); g.quadraticCurveTo(0, -t * 2.5, w, t); g.quadraticCurveTo(0, -t * 0.5, -w, t); }
      else if (kind === 2) { g.ellipse(0, 0, w, t * 1.4, 0, 0, 7); }
      else if (kind === 3) { g.moveTo(-w, t); g.lineTo(w, -t); g.lineTo(w, t * 0.2); g.lineTo(-w, t * 2); }
      else { g.ellipse(0, 0, w, t, 0, 0, 7); }
      g.fill(); g.restore();
    }
    // nose shading (the nose itself is a 3D part)
    // mouth
    const my = 0.5 + (f.mouthY - 13) * 0.035, mw = sz * 0.36 * (0.75 + f.mouthScale * 0.07), ma = 1.1 - f.mouthAspect * 0.08;
    const lip = col(U.MOUTH, f.mouthColor);
    { const [x, y] = P(0, my); const kind = (f.mouthType | 0) % 5;
      g.save(); g.translate(x, y);
      if (kind === 1 || kind === 4) { // open
        g.fillStyle = '#5a1a1a'; g.beginPath(); g.ellipse(0, mw * 0.1, mw * 0.7, mw * 0.4 * ma, 0, 0, Math.PI); g.fill();
        g.fillStyle = '#fff'; g.fillRect(-mw * 0.5, 0, mw, mw * 0.1);
        g.strokeStyle = lip; g.lineWidth = 4; g.beginPath(); g.ellipse(0, mw * 0.1, mw * 0.7, mw * 0.4 * ma, 0, 0, Math.PI); g.lineTo(-mw * 0.7, mw * 0.1); g.stroke();
      } else {
        g.strokeStyle = lip; g.lineWidth = 8 * ma; g.lineCap = 'round'; g.beginPath();
        const curve = kind === 2 ? 0.05 : kind === 3 ? 0.5 : 0.35;
        g.moveTo(-mw * 0.7, 0); g.quadraticCurveTo(0, mw * curve * ma, mw * 0.7, 0); g.stroke();
      }
      g.restore(); }
    // moustache and beard (painted, with some depth from the beard shape on the jaw)
    const hairCol = col(U.HAIR, f.beardColor);
    if (f.mustacheType) {
      const [x, y] = P(0, my - 0.15 - (f.mustacheY - 10) * 0.02), w = sz * 0.22 * (0.7 + f.mustacheScale * 0.08);
      g.fillStyle = hairCol; g.beginPath(); g.moveTo(-w, w * 0.15); g.quadraticCurveTo(-w * 0.5, -w * 0.45, 0, -w * 0.12); g.quadraticCurveTo(w * 0.5, -w * 0.45, w, w * 0.15); g.quadraticCurveTo(0, w * 0.05, -w, w * 0.15);
      g.translate(x, y); g.fill(); g.setTransform(1, 0, 0, 1, 0, 0);
    }
    if (f.beardType) {
      g.fillStyle = hairCol; g.globalAlpha = 0.95;
      const [x, y] = P(0, 0.72), long = [0, .35, .5, .6, .45, .3, .2][f.beardType] || .3;
      g.beginPath();
      if (f.beardType === 1 || f.beardType === 2) g.ellipse(x, y + sz * 0.45, sz * 0.25, sz * long, 0, 0, 7);
      else { g.ellipse(x, y, sz * 1.05, sz * (0.3 + long), 0, 0, Math.PI); g.rect(x - sz * 1.05, y - sz * 0.25, sz * 0.25, sz * 0.25); g.rect(x + sz * 0.8, y - sz * 0.25, sz * 0.25, sz * 0.25); }
      g.fill(); g.globalAlpha = 1;
      // the mouth stays visible through a full beard
      if (f.beardType >= 3) { const [mx, my2] = P(0, my); g.fillStyle = skin; g.beginPath(); g.ellipse(mx, my2, sz * 0.22, sz * 0.09, 0, 0, 7); g.fill(); g.strokeStyle = lip; g.lineWidth = 4; g.beginPath(); g.moveTo(mx - sz * 0.15, my2); g.lineTo(mx + sz * 0.15, my2); g.stroke(); }
    }
    if (f.moleType) { const [x, y] = P(-0.6 + f.moleX * 0.07, -0.5 + f.moleY * 0.04); g.fillStyle = '#3a2418'; g.beginPath(); g.arc(x, y, 2 + f.moleScale * 0.6, 0, 7); g.fill(); }
    return cv;
  }

  function buildMeshes(f, U) {
    const solid = new Mesh(), head = new Mesh(), glass = new Mesh();
    const fs = FACES[f.facelineType] || FACES[0];
    const skin = hex(U.SKIN[f.facelineColor] || U.SKIN[0]);
    const hairC = hex(U.colorOf(U.HAIR, f.hairColor)), shirt = hex(U.FAV[f.favoriteColor]?.[1] || '#888');
    const tall = 0.85 + (f.height / 127) * 0.4, wide = 0.8 + (f.build / 127) * 0.45;
    const HY = 1.35 * tall + 0.55; // head centre
    // head: a reshaped ellipsoid with the face texture on the front
    const headShape = (x, y, z) => {
      let k = 1 + fs[3] * Math.exp(-((y + 0.25) ** 2) * 18) * (z > 0 ? 1 : 0.4);
      if (y < 0) k *= 1 - fs[1] * (-y) ** 1.5;
      return [x * 0.82 * fs[0] * k, y * (y < 0 ? 1 + fs[2] : 1) * 0.95, z * 0.82 * k];
    };
    ellipsoid(head, { cy: HY, color: skin, uv: true, seg: 48, rings: 32, shape: headShape });
    // ears
    for (const d of [-1, 1]) ellipsoid(solid, { cx: d * 0.8 * fs[0], cy: HY - 0.05, rx: 0.12, ry: 0.2, rz: 0.1, color: skin, seg: 12, rings: 8 });
    // nose: a soft wedge on the face, by type, size and height
    const nt = (f.noseType | 0) % 4, ns = 0.7 + f.noseScale * 0.08, ny = HY - 0.06 - (f.noseY - 9) * 0.03;
    ellipsoid(solid, { cy: ny, cz: 0.78, rx: [0.09, 0.12, 0.07, 0.1][nt] * ns, ry: [0.12, 0.1, 0.15, 0.09][nt] * ns, rz: [0.1, 0.08, 0.12, 0.13][nt] * ns, color: skin.map(c => c * 0.97), seg: 14, rings: 10 });
    // hair
    const st = styleOf(f), flip = f.hairFlip ? -1 : 1;
    const hairBase = { cy: HY, color: hairC, seg: 40, rings: 28 };
    const sc = (k) => (x, y, z) => headShape(x * k, y * k, z * k);
    if (st !== 'bald') {
      const front = { short: 0.45, side: 0.4, bob: 0.4, long: 0.4, spiky: 0.5, bun: 0.5, ponytail: 0.5, curly: 0.42, buzz: 0.6 }[st];
      const back = { short: 0.1, side: 0.05, bob: -0.45, long: -0.55, spiky: 0.15, bun: 0.15, ponytail: 0.15, curly: -0.2, buzz: 0.2 }[st];
      const k = st === 'buzz' ? 1.02 : st === 'curly' ? 1.14 : 1.07;
      ellipsoid(solid, { ...hairBase, rx: 1, ry: 1, rz: 1,
        shape: (x, y, z, ux, uy, uz) => {
          let [a, b, c] = sc(k)(x, y, z);
          if (st === 'spiky' && uy > 0.2) { const n = Math.abs(Math.sin(ux * 9) * Math.sin(uz * 9)); a *= 1 + n * 0.25; b *= 1 + n * 0.3; c *= 1 + n * 0.25; }
          if (st === 'curly') { const n = Math.sin(ux * 14) * Math.sin(uy * 14) * Math.sin(uz * 14); a *= 1 + n * 0.05; b *= 1 + n * 0.05; c *= 1 + n * 0.05; }
          if ((st === 'long' || st === 'bob') && uy < 0.1 && uz < 0.55) { b -= (st === 'long' ? 0.35 : 0.12) * (0.1 - uy); } // falls down at the back and sides
          return [a, b, c];
        },
        keep: (u, v, x, y, z) => {
          if (z > 0.3) { // the face: hair only above the hairline (a side parting tilts it)
            const line = front - (st === 'side' ? flip * x * 0.25 : 0);
            return y > line;
          }
          return y > back - (st === 'long' || st === 'bob' ? 0.3 * (1 - Math.max(0, z)) : 0);
        } });
      if (st === 'side') ellipsoid(solid, { cx: flip * 0.3, cy: HY + 0.62, cz: 0.55, rx: 0.42, ry: 0.16, rz: 0.22, color: hairC, seg: 16, rings: 10 }); // the fringe
      if (st === 'bun') ellipsoid(solid, { cy: HY + 0.75, cz: -0.45, rx: 0.32, ry: 0.3, rz: 0.3, color: hairC, seg: 18, rings: 12 });
      if (st === 'ponytail') { ellipsoid(solid, { cy: HY + 0.35, cz: -0.85, rx: 0.14, ry: 0.14, rz: 0.14, color: hairC, seg: 12, rings: 8 }); tube(solid, [[0, HY + 0.3, -0.92], [0, HY - 0.1, -1.05], [0, HY - 0.6, -1], [0, HY - 0.9, -0.92]], 0.16, hairC); }
    }
    // glasses: frames as tubes, lenses tinted or clear
    if (f.glassType) {
      const gc = hex(U.colorOf(U.GLASS, f.glassColor)), gs = 0.8 + f.glassScale * 0.06, gy = HY + 0.08 - (f.glassY - 10) * 0.03;
      const ex = 0.22 + f.eyeX * 0.045, R = 0.2 * gs, round = f.glassType % 2 === 1;
      for (const d of [-1, 1]) {
        const cx = d * (0.33 * fs[0] + ex * 0.3), pts = [];
        for (let s = 0; s < 28; s++) { const a = s / 28 * 2 * Math.PI; const r = round ? 1 : 1 / Math.max(Math.abs(Math.cos(a)), Math.abs(Math.sin(a))) ** 0.6; pts.push([cx + Math.cos(a) * R * r, gy + Math.sin(a) * R * 0.8 * r, 0.86]); }
        tube(solid, pts, 0.018, gc, true, 6);
        tube(solid, [[d * (0.33 * fs[0] + ex * 0.3 + R), gy, 0.86], [d * 0.8 * fs[0], gy + 0.02, 0.1]], 0.015, gc, false, 6);
        if (f.glassType >= 10) disc(glass, cx, gy, 0.86, R, R * 0.8, f.glassType >= 15 ? [0.08, 0.08, 0.1] : gc);
      }
      tube(solid, [[-(0.33 * fs[0] + ex * 0.3 - R), gy, 0.86], [0, gy + 0.03, 0.9], [0.33 * fs[0] + ex * 0.3 - R, gy, 0.86]], 0.016, gc, false, 6);
    }
    // body: neck, torso in the favourite colour, arms, legs
    ellipsoid(solid, { cy: HY - 0.95, rx: 0.2, ry: 0.25, rz: 0.2, color: skin, seg: 14, rings: 8 });
    const ty = HY - 1.55 * tall;
    ellipsoid(solid, { cy: ty, rx: 0.55 * wide, ry: 0.62 * tall, rz: 0.38 * wide, color: shirt, seg: 28, rings: 18 });
    for (const d of [-1, 1]) {
      tube(solid, [[d * 0.55 * wide, ty + 0.4 * tall, 0], [d * 0.75 * wide, ty - 0.1 * tall, 0.05], [d * 0.8 * wide, ty - 0.55 * tall, 0.1]], 0.13 * Math.sqrt(wide), shirt, false, 10);
      ellipsoid(solid, { cx: d * 0.8 * wide, cy: ty - 0.68 * tall, cz: 0.1, rx: 0.13, ry: 0.13, rz: 0.13, color: skin, seg: 10, rings: 8 });
      tube(solid, [[d * 0.22 * wide, ty - 0.5 * tall, 0], [d * 0.24 * wide, ty - 1.15 * tall, 0], [d * 0.24 * wide, ty - 1.6 * tall, 0.02]], 0.16 * Math.sqrt(wide), [0.18, 0.2, 0.28], false, 10);
      ellipsoid(solid, { cx: d * 0.24 * wide, cy: ty - 1.68 * tall, cz: 0.1, rx: 0.17, ry: 0.1, rz: 0.26, color: [0.12, 0.12, 0.14], seg: 12, rings: 8 });
    }
    return { solid, head, glass, HY, feet: ty - 1.78 * tall };
  }

  // ---------- WebGL
  const VS = `attribute vec3 p; attribute vec3 n; attribute vec2 t; attribute vec3 c;
    uniform mat4 mvp; uniform mat4 model; varying vec3 vn; varying vec2 vt; varying vec3 vc;
    void main() { gl_Position = mvp * vec4(p, 1.0); vn = (model * vec4(n, 0.0)).xyz; vt = t; vc = c; }`;
  const FS = `precision mediump float; varying vec3 vn; varying vec2 vt; varying vec3 vc;
    uniform sampler2D tex; uniform float useTex; uniform float alpha;
    void main() {
      vec3 base = vc;
      if (useTex > 0.5 && vt.x >= 0.0) base = texture2D(tex, vec2(fract(vt.x), vt.y)).rgb;
      vec3 N = normalize(vn);
      float d = max(dot(N, normalize(vec3(0.4, 0.7, 0.8))), 0.0);
      float rim = pow(1.0 - max(N.z, 0.0), 3.0) * 0.12;
      gl_FragColor = vec4(base * (0.42 + 0.62 * d) + rim, alpha);
    }`;

  function create(canvas, U = MiiUI) {
    const gl = canvas.getContext('webgl', { antialias: true, preserveDrawingBuffer: true, alpha: true });
    if (!gl) return null;
    const sh = (type, src) => { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s)); return s; };
    const prog = gl.createProgram();
    gl.attachShader(prog, sh(gl.VERTEX_SHADER, VS)); gl.attachShader(prog, sh(gl.FRAGMENT_SHADER, FS)); gl.linkProgram(prog);
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) return null;
    gl.useProgram(prog);
    const loc = k => gl.getAttribLocation(prog, k), uni = k => gl.getUniformLocation(prog, k);
    const A = { p: loc('p'), n: loc('n'), t: loc('t'), c: loc('c') };
    const uIdx = gl.getExtension('OES_element_index_uint');
    const tex = gl.createTexture();
    let meshes = [], yaw = 0.35, pitch = 0.05, idle = true, frame = 0, raf = 0, fields = null, layout = null, lost = false;
    const upload = (m, kind) => {
      const buf = (data, T = Float32Array) => { const b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b); gl.bufferData(gl.ARRAY_BUFFER, new T(data), gl.STATIC_DRAW); return b; };
      const ib = gl.createBuffer(); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ib);
      const big = m.p.length / 3 > 65535;
      gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, big ? new Uint32Array(m.i) : new Uint16Array(m.i), gl.STATIC_DRAW);
      return { kind, p: buf(m.p), n: buf(m.n), t: buf(m.t), c: buf(m.c), ib, count: m.i.length, type: big ? gl.UNSIGNED_INT : gl.UNSIGNED_SHORT, bufs: null };
    };
    const free = () => { for (const m of meshes) { for (const b of [m.p, m.n, m.t, m.c, m.ib]) gl.deleteBuffer(b); } meshes = []; };
    function set(f) {
      fields = { ...f };
      free();
      const b = buildMeshes(fields, U);
      layout = b;
      if (!uIdx && [b.solid, b.head, b.glass].some(m => m.p.length / 3 > 65535)) throw new Error('mesh too large');
      meshes = [upload(b.head, 'head'), upload(b.solid, 'solid'), upload(b.glass, 'glass')];
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, faceTexture(fields, U));
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.REPEAT); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      draw();
    }
    function draw() {
      if (!layout || lost) return;
      const w = canvas.clientWidth || canvas.width, h = canvas.clientHeight || canvas.height, dpr = Math.min(2, window.devicePixelRatio || 1);
      if (canvas.width !== Math.round(w * dpr) || canvas.height !== Math.round(h * dpr)) { canvas.width = Math.round(w * dpr); canvas.height = Math.round(h * dpr); }
      gl.viewport(0, 0, canvas.width, canvas.height);
      gl.clearColor(0, 0, 0, 0); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
      gl.enable(gl.DEPTH_TEST); gl.disable(gl.CULL_FACE);
      const mid = (layout.HY + 0.9 + layout.feet) / 2, span = layout.HY + 1.0 - layout.feet;
      const model = M.mul(M.rotX(pitch), M.mul(M.rotY(yaw), M.trans(0, -mid, 0)));
      const dist = span * 1.35;
      const mvp = M.mul(M.persp(0.75, canvas.width / canvas.height, 0.1, 50), M.mul(M.trans(0, 0, -dist), model));
      gl.uniformMatrix4fv(uni('mvp'), false, new Float32Array(mvp));
      gl.uniformMatrix4fv(uni('model'), false, new Float32Array(model));
      gl.uniform1i(uni('tex'), 0);
      for (const m of meshes) {
        if (m.kind === 'glass') { gl.enable(gl.BLEND); gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA); gl.depthMask(false); }
        gl.uniform1f(uni('useTex'), m.kind === 'head' ? 1 : 0);
        gl.uniform1f(uni('alpha'), m.kind === 'glass' ? (fields.glassType >= 15 ? 0.85 : 0.35) : 1);
        for (const [k, b, n] of [['p', m.p, 3], ['n', m.n, 3], ['t', m.t, 2], ['c', m.c, 3]]) { gl.bindBuffer(gl.ARRAY_BUFFER, b); gl.enableVertexAttribArray(A[k]); gl.vertexAttribPointer(A[k], n, gl.FLOAT, false, 0, 0); }
        gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, m.ib);
        gl.drawElements(gl.TRIANGLES, m.count, m.type, 0);
        if (m.kind === 'glass') { gl.disable(gl.BLEND); gl.depthMask(true); }
      }
      frame++;
    }
    // turning: drag with the mouse or a finger; rotate(dx, dy) for a controller's right stick
    let drag = null;
    canvas.addEventListener('pointerdown', e => { drag = [e.clientX, e.clientY]; idle = false; canvas.setPointerCapture?.(e.pointerId); });
    canvas.addEventListener('pointermove', e => { if (!drag) return; rotate((e.clientX - drag[0]) * 0.012, (e.clientY - drag[1]) * 0.008); drag = [e.clientX, e.clientY]; });
    canvas.addEventListener('pointerup', () => { drag = null; });
    canvas.addEventListener('webglcontextlost', e => { e.preventDefault(); lost = true; });
    function rotate(dx, dy) { yaw += dx; pitch = Math.max(-0.6, Math.min(0.6, pitch + dy)); idle = false; draw(); }
    // a slow turn while nobody touches it (not with reduced or no animations)
    const loop = () => { if (!canvas.isConnected) { stop(); return; } if (idle && !document.body.classList.contains('anim-off') && !document.body.classList.contains('anim-reduced')) { yaw += 0.006; draw(); } raf = requestAnimationFrame(loop); };
    const stop = () => { cancelAnimationFrame(raf); free(); };
    raf = requestAnimationFrame(loop);
    const api = { set, rotate, draw, stop, get frames() { return frame; }, get yaw() { return yaw; }, style: () => styleOf(fields || {}), gl };
    canvas._mii3d = api;
    return api;
  }
  return { create, HAIRSTYLES, styleOf, buildMeshes, faceTexture };
})();
