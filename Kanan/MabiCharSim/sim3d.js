/* Mabinogi Character Simulator: 3D Engine (sim3d.js)
 *
 * Built on MabiPacks (packs.js) and Three.js r174 (three-bundle.min.js).
 * Renders a fully customizable Mabinogi player character (Human/Elf/Giant, M/F)
 * with live face/eye/mouth texture compositing, body proportion scaling, multi-slot
 * equipment + dye slots (matching MabiWiki's exact D3D9 shader & color maps),
 * seam welding, continuous .ani animation playback, and customizable solid background.
 */
(function (root) {
  'use strict';

  const enc = new TextDecoder('latin1');
  const P = () => root.MabiPacks;
  const decodeDds = (d) => P().decodeDds(d);

  function cstr(u8, at, n) {
    let end = at;
    const stop = Math.min(at + n, u8.length);
    while (end < stop && u8[end] !== 0) end++;
    return enc.decode(u8.subarray(at, end));
  }

  const bs = (s) => s.replace(/\//g, '\\');
  const cmp = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
  const push = (m, k, v) => { const a = m.get(k); if (a) a.push(v); else m.set(k, [v]); };
  const ATTR = /([\w\-]+)\s*=\s*"([^"]*)"/g;
  const attrs = (s) => { const o = {}; for (const m of s.matchAll(ATTR)) o[m[1]] = m[2]; return o; };
  const ENTITIES = { '&lt;': '<', '&gt;': '>', '&quot;': '"', '&apos;': "'", '&amp;': '&' };
  const decodeEntities = (s) => (s || '').replace(/&(lt|gt|quot|apos|amp);/g, (m) => ENTITIES[m]);

  function hexColor(v) {
    if (typeof v === 'number') {
      return '#' + (v & 0xffffff).toString(16).padStart(6, '0');
    }
    const s = String(v || '').trim();
    return /^#?(?:[0-9a-f]{2})?[0-9a-f]{6}$/i.test(s) ? '#' + s.slice(-6).toLowerCase() : null;
  }

  function hexRgb(hex) {
    const n = parseInt((hex || '#808080').slice(1), 16);
    return [((n >> 16) & 255) / 255, ((n >> 8) & 255) / 255, (n & 255) / 255];
  }

  // ======================================================================================
  // Matrix & Quaternion Math
  // ======================================================================================

  const IDENTITY = new Float64Array([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]);

  function mul4(a, b) {
    const o = new Float64Array(16);
    for (let r = 0; r < 4; r++) {
      for (let c = 0; c < 4; c++) {
        o[r * 4 + c] =
          a[r * 4] * b[c] +
          a[r * 4 + 1] * b[4 + c] +
          a[r * 4 + 2] * b[8 + c] +
          a[r * 4 + 3] * b[12 + c];
      }
    }
    return o;
  }

  function invert4(m) {
    const o = new Float64Array(16);
    const [a, b, c, d, e, f, g, h, i, j, k, l, mm, n, oo, p] = m;
    o[0] = f * k * p - f * l * oo - j * g * p + j * h * oo + n * g * l - n * h * k;
    o[4] = -e * k * p + e * l * oo + i * g * p - i * h * oo - mm * g * l + mm * h * k;
    o[8] = e * j * p - e * l * n - i * f * p + i * h * n + mm * f * l - mm * h * j;
    o[12] = -e * j * oo + e * k * n + i * f * oo - i * g * n - mm * f * k + mm * g * j;
    o[1] = -b * k * p + b * l * oo + j * c * p - j * d * oo - n * c * l + n * d * k;
    o[5] = a * k * p - a * l * oo - i * c * p + i * d * oo + mm * c * l - mm * d * k;
    o[9] = -a * j * p + a * l * n + i * b * p - i * d * n - mm * b * l + mm * d * j;
    o[13] = a * j * oo - a * k * n - i * b * oo + i * c * n + mm * b * k - mm * c * j;
    o[2] = b * g * p - b * h * oo - f * c * p + f * d * oo + n * c * h - n * d * g;
    o[6] = -a * g * p + a * h * oo + e * c * p - e * d * oo - mm * c * h + mm * d * g;
    o[10] = a * f * p - a * h * n - e * b * p + e * d * n + mm * b * h - mm * d * f;
    o[14] = -a * f * oo + a * g * n + e * b * oo - e * c * n - mm * b * g + mm * c * f;
    o[3] = -b * g * l + b * h * k + f * c * l - f * d * k - j * c * h + j * d * g;
    o[7] = a * g * l - a * h * k - e * c * l + e * d * k + i * c * h - i * d * g;
    o[11] = -a * f * l + a * h * j + e * b * l - e * d * j - i * b * h + i * d * f;
    o[15] = a * f * k - a * g * j - e * b * k + e * c * j + i * b * g - i * c * f;
    const det = a * o[0] + b * o[4] + c * o[8] + d * o[12];
    if (!det) return IDENTITY;
    for (let x = 0; x < 16; x++) o[x] /= det;
    return o;
  }

  function quatSlerp(a, b, t) {
    let ax = a[0], ay = a[1], az = a[2], aw = a[3];
    let bx = b[0], by = b[1], bz = b[2], bw = b[3];
    let dot = ax * bx + ay * by + az * bz + aw * bw;
    if (dot < 0) {
      dot = -dot;
      bx = -bx; by = -by; bz = -bz; bw = -bw;
    }
    let s0, s1;
    if (dot > 0.9995) {
      s0 = 1 - t;
      s1 = t;
    } else {
      const th = Math.acos(Math.min(1, dot));
      const inv = 1 / Math.sin(th);
      s0 = Math.sin((1 - t) * th) * inv;
      s1 = Math.sin(t * th) * inv;
    }
    const rx = s0 * ax + s1 * bx, ry = s0 * ay + s1 * by, rz = s0 * az + s1 * bz, rw = s0 * aw + s1 * bw;
    const len = Math.hypot(rx, ry, rz, rw) || 1;
    return [rx / len, ry / len, rz / len, rw / len];
  }

  // ======================================================================================
  // PMG / FRM / ANI Parsers (exact MabiPro formats, matching viewer3d.js)
  // ======================================================================================

  function parsePmg(d) {
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const parts = [];
    if (d.length < 0x8e || cstr(d, 0, 4) !== 'pmg') return { parts, problem: 'not a pmg', dv };
    let pos = dv.getUint32(6, true), problem = null;
    const f32 = (at, n) => { const a = new Float32Array(n); for (let i = 0; i < n; i++) a[i] = dv.getFloat32(at + 4 * i, true); return a; };
    while (pos + 10 <= d.length) {
      if (cstr(d, pos, 4) !== 'pm!') { problem = 'no chunk at ' + pos; break; }
      const version = dv.getUint16(pos + 4, true), chunkSize = dv.getUint32(pos + 6, true), S = pos;
      const m = {};
      let p, counts;
      try {
        if (version === 0x0701) {
          m.bone = cstr(d, S + 0x0a, 32); m.name = cstr(d, S + 0x2a, 128); m.joint = cstr(d, S + 0xaa, 32);
          m.stat = cstr(d, S + 0xca, 32); m.unknown = cstr(d, S + 0xea, 32); m.colormap = cstr(d, S + 0x10a, 32);
          m.minor = f32(S + 0x12a, 16); m.major = f32(S + 0x16a, 16); m.part = dv.getInt32(S + 0x1aa, true); m.texture = cstr(d, S + 0x1b6, 32);
          m.alpha = dv.getUint32(S + 0x1ae, true) === 1;
          p = S + 0x1d6;
          counts = []; for (let i = 0; i < 30; i++) counts.push(dv.getInt32(p + 4 * i, true));
          p += 120;
        } else if (version === 0x0002) {
          m.minor = f32(S + 0x0a, 16); m.major = f32(S + 0x4a, 16); m.part = dv.getInt32(S + 0x8a, true);
          m.alpha = dv.getUint32(S + 0x8e, true) === 1;
          p = S + 0x96;
          counts = []; for (let i = 0; i < 30; i++) counts.push(dv.getInt32(p + 4 * i, true));
          p += 120;
          const names = [];
          for (let k = 0; k < 7; k++) {
            const n = dv.getUint32(p, true);
            if (n > 1024 || p + 4 + n > d.length) throw new Error('bad names');
            names.push(cstr(d, p + 4, n)); p += 4 + n;
          }
          [m.bone, m.name, m.joint, m.stat, m.unknown, m.colormap, m.texture] = names;
        } else { problem = 'chunk version 0x' + version.toString(16); break; }
        const tag = dv.getInt32(p, true);
        if (tag !== 64 && tag !== 0) { problem = 'no 64 tag'; break; }
      } catch (e) { problem = 'short chunk'; break; }
      p += 4 + 60;
      const [faceCount, vertexCount] = [counts[10], counts[14]];
      const [faceBytes, stripBytes, vertexBytes, skinBytes] = counts.slice(25, 29);
      if ([faceCount, vertexCount, faceBytes, stripBytes, vertexBytes, skinBytes].some((x) => x < 0) ||
          faceCount * 2 > faceBytes || vertexCount * 36 > vertexBytes ||
          p + faceBytes + stripBytes + vertexBytes > d.length) { problem = 'bad counts'; break; }
      m.faces = new Uint16Array(faceCount - (faceCount % 3));
      for (let i = 0; i < m.faces.length; i++) m.faces[i] = dv.getUint16(p + 2 * i, true);
      p += faceBytes + stripBytes;
      m.vertexCount = vertexCount;
      m.vertexAt = p;
      m.skinCount = counts[15] > 0 && counts[15] * 16 <= skinBytes && p + vertexBytes + skinBytes <= d.length ? counts[15] : 0;
      m.skinAt = p + vertexBytes;
      parts.push(m);
      pos = S + chunkSize;
      if (chunkSize <= 0 || pos <= S) break;
    }
    readSubgroups(d, dv, parts);
    return { parts, problem, dv };
  }

  function readSubgroups(d, dv, parts) {
    const entries = [];
    try {
      const end = dv.getUint32(6, true), subs = dv.getUint32(138, true);
      let p = 142;
      for (let s = 0; s < subs && s < 4096 && p + 68 <= end; s++) {
        const key1 = cstr(d, p, 32).toLowerCase(), key2 = cstr(d, p + 32, 32).toLowerCase(), count = dv.getUint32(p + 64, true);
        p += 68;
        for (let k = 0; k < count && p + 204 <= end; k++, p += 204) {
          entries.push({ key1, key2, sub: s, name: cstr(d, p + 4, 32), meshName: cstr(d, p + 36, 128), joint: cstr(d, p + 164, 32) });
        }
      }
    } catch (e) { entries.length = 0; }
    const lined = entries.length === parts.length && entries.every((e, i) =>
      e.name.toLowerCase() === parts[i].bone.toLowerCase() ||
      (e.meshName && parts[i].name && e.meshName.toLowerCase() === parts[i].name.toLowerCase()));
    parts.forEach((m, i) => {
      const e = lined ? entries[i] : null;
      m.key1 = e ? e.key1 : (m.stat || '').toLowerCase();
      m.key2 = e ? e.key2 : '';
      m.sub = e ? e.sub : -1;
      m.linked = e ? e.name === e.joint : true;
    });
  }

  function parseFrm(d) {
    const bones = new Map();
    if (!d || d.length < 8 || cstr(d, 0, 4) !== 'pf!') return bones;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const count = dv.getUint16(6, true);
    for (let i = 0; i < count; i++) {
      const R = 8 + i * 0x104;
      if (R + 0x104 > d.length) break;
      const m = new Float64Array(16);
      for (let k = 0; k < 16; k++) m[k] = dv.getFloat32(R + 0x40 + 4 * k, true);
      bones.set(cstr(d, R + 0xc0, 32).replace(/^[_-]+/, '').toLowerCase(), m);
    }
    return bones;
  }

  function parseSkeleton(d) {
    const bones = [];
    if (!d || d.length < 8 || cstr(d, 0, 4) !== 'pf!') return bones;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const count = dv.getUint16(6, true);
    for (let i = 0; i < count; i++) {
      const R = 8 + i * 0x104;
      if (R + 0x104 > d.length) break;
      const mat = (o) => { const m = new Float64Array(16); for (let k = 0; k < 16; k++) m[k] = dv.getFloat32(R + o + 4 * k, true); return m; };
      const parent = d[R + 0xe1];
      const world = mat(0x40);
      bones.push({
        key: cstr(d, R + 0xc0, 32).replace(/^[_-]+/, '').toLowerCase(),
        parent: parent === 255 ? -1 : parent,
        world,
        invWorld: invert4(world),
        local: mat(0x80),
      });
    }
    return bones;
  }

  function parseAni(d) {
    const tracks = [];
    let duration = 0;
    if (!d || d.length < 0x3a || cstr(d, 0, 4) !== 'pa!') return { tracks, duration: 0 };
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    // Header u16 at offset 14 is ticks-per-second (3ds Max standard 4800 = 30fps * 160 ticks/frame)
    const hdrTps = dv.getUint16(14, true);
    const ticksPerMs = (hdrTps >= 100 && hdrTps <= 60000) ? (hdrTps / 1000) : 4.8;
    const hdrDur = dv.getUint32(0x16, true); // fallback header duration (in ticks)
    let p = 0x3a;
    while (p + 24 <= d.length) {
      const n = dv.getUint16(p + 4, true);
      if (p + 24 + n * 36 > d.length) break;
      const keys = [];
      for (let i = 0; i < n; i++) {
        const k = p + 24 + 36 * i;
        const time = dv.getUint32(k, true) / ticksPerMs;
        if (time > duration) duration = time;
        keys.push({
          time,
          pos: [dv.getFloat32(k + 4, true), dv.getFloat32(k + 8, true), dv.getFloat32(k + 12, true)],
          rot: [dv.getFloat32(k + 20, true), dv.getFloat32(k + 24, true), dv.getFloat32(k + 28, true), dv.getFloat32(k + 32, true)],
        });
      }
      tracks.push(keys);
      p += 24 + n * 36;
    }
    if (!duration && hdrDur > 0 && hdrDur < 3000000) duration = hdrDur / ticksPerMs;
    return { tracks, duration };
  }

  const boneName = (name) => (name || '').replace(/^[\s_-]+/, '').trim().toLowerCase();
  function boneKey(bones, name) {
    const k = boneName(name);
    if (bones.has(k)) return k;
    const m = /^(.*[a-z])(\d+|_[a-z]+)$/.exec(k);
    if (m && bones.has(m[1])) return m[1];
    return bones.has(k + '1') ? k + '1' : null;
  }

  // ======================================================================================
  // Materials & Color Maps (matching MabiWiki viewer3d.js)
  // ======================================================================================

  function summarizeRenderState(t) {
    const out = {};
    const b = /<Blend\s+Enable="(\w+)"\s+Op="D3DBLENDOP_(\w+)"\s+Src="D3DBLEND_(\w+)"\s+Dest="D3DBLEND_(\w+)"/.exec(t);
    out.blend = b && b[1] === 'true' ? [b[3], b[4], b[2]] : null;
    const z = /<ZDepthTest\s+Enable="(\w+)"[^>]*WriteEnable="(\w+)"/.exec(t);
    out.ztest = z ? z[1] === 'true' : true;
    out.zwrite = z ? z[2] === 'true' : true;
    const a = /<AlphaTest\s+Enable="(\w+)"\s+Ref="(\w+)"/.exec(t);
    out.alphatest = a && a[1] === 'true' ? (parseInt(a[2], 16) + 0.5) / 255 : null;
    const c = /CullMode="D3DCULL_(\w+)"/.exec(t);
    out.cull = c ? c[1] : 'CCW';
    const stages = [...t.matchAll(/<TssList\s+ColorOp="D3DTOP_(\w+)"[^>]*?TexCoord="(\w+)"/g)];
    out.op = stages[0] ? stages[0][1] : '';
    out.op1 = stages[1] ? stages[1][1] : 'DISABLE';
    out.tc1 = stages[1] ? stages[1][2] : '';
    const ss = /<SsList\s+AddressU="D3DTADDRESS_(\w+)"\s+AddressV="D3DTADDRESS_(\w+)"/.exec(t);
    out.addr = ss ? [ss[1], ss[2]] : ['WRAP', 'WRAP'];
    const ao = /AlphaOp="D3DTOP_(\w+)"\s+AlphaArg1="D3DTA_(\w+)"\s+AlphaArg2="D3DTA_(\w+)"/.exec(t);
    out.vertexAlpha = !!ao && (ao[1] === 'SELECTARG1' ? ao[2] === 'DIFFUSE' : ao[1] === 'SELECTARG2' ? ao[3] === 'DIFFUSE' : ao[2] === 'DIFFUSE' || ao[3] === 'DIFFUSE');
    return out;
  }

  function materials(packs) {
    return packs.once('sim_materials', async () => {
      const names = [...packs.entries.keys()].filter((n) => n.startsWith('material/_define/') && n.endsWith('.xml'));
      const textures = new Map(), states = new Map();
      // Batch in chunks to avoid starving the browser if using HTTP pack bridge
      const CHUNK = 48;
      for (let i = 0; i < names.length; i += CHUNK) {
        const slice = names.slice(i, i + CHUNK);
        const texts = await Promise.all(slice.map((n) => packs.text(n).then((t) => [n, t || ''])));
        for (const [n, t] of texts) {
          if (n.startsWith('material/_define/render_state/')) {
            states.set(n.split('/').pop().slice(0, -4), summarizeRenderState(t));
          } else if (n.startsWith('material/_define/material/')) {
            const head = /<xml\b([^>]*)>/.exec(t);
            if (!head) continue;
            const a = attrs(head[1]);
            for (const m of t.matchAll(/<TextureDesc\s+Name="([^"]*)"/g)) {
              const k = m[1].toLowerCase();
              if (!textures.has(k)) textures.set(k, [a.Name || '', a.RenderState || '', a.GlossTexture || '', a.ReceiveMainLight === 'true']);
            }
          }
        }
      }
      return { textures, states };
    });
  }

  function renderState(mats, texture) {
    const m = mats.textures.get((texture || '').toLowerCase());
    if (!m) return null;
    const st = mats.states.get(m[1].toLowerCase()) || summarizeRenderState('');
    return { material: m[0], rs: m[1], gloss: m[2] || '', mainLight: !!m[3], ...st };
  }

  function byBase(packs) {
    return packs.once('sim_bases', () => {
      const pmg = new Map(), dds = new Map(), frm = new Map();
      for (const n of packs.entries.keys()) {
        const model = n.startsWith('gfx/char/') || n.startsWith('gfx/scene/');
        if (model && n.endsWith('.pmg')) push(pmg, n.slice(n.lastIndexOf('/') + 1, -4), n);
        else if (n.startsWith('material/') && n.endsWith('.dds')) push(dds, n.slice(n.lastIndexOf('/') + 1, -4), n);
        else if (model && n.endsWith('.frm')) push(frm, n.slice(n.lastIndexOf('/') + 1, -4), n);
      }
      return { pmg, dds, frm };
    });
  }

  function findPmgs(bases, mesh, folder, subFolder) {
    const paths = bases.pmg.get((mesh || '').toLowerCase());
    if (!paths) return [];
    return [...paths].sort((a, b) =>
      (folder ? (!a.includes(folder)) - (!b.includes(folder)) : 0) ||
      (subFolder ? (!a.includes(subFolder)) - (!b.includes(subFolder)) : 0) ||
      a.includes('chapter4') - b.includes('chapter4') ||
      (!a.startsWith('gfx/char/')) - (!b.startsWith('gfx/char/')) ||
      cmp(bs(a), bs(b)));
  }

  function pocketSubFolderHint(pocket) {
    if (pocket === 3) return '/face/';
    if (pocket === 4) return '/hair/';
    if (pocket === 5) return '/wear/';
    if (pocket === 6) return '/glove/';
    if (pocket === 7) return '/shoes/';
    if (pocket === 8) return '/helmet/';
    if (pocket === 9) return '/robe/';
    if (pocket === 10 || pocket === 11 || pocket === 12 || pocket === 13) return '/tool/';
    return '';
  }

  function findRaceFile(list, near) {
    if (!list) return null;
    const dir = near ? near.slice(0, near.lastIndexOf('/') + 1) : '';
    return [...list].sort((a, b) => (!a.startsWith(dir)) - (!b.startsWith(dir)) ||
      a.includes('/custom/') - b.includes('/custom/') || cmp(bs(a), bs(b)))[0];
  }

  function findDds(bases, name) {
    const paths = bases.dds.get((name || '').toLowerCase());
    if (!paths) return null;
    return [...paths].sort((a, b) => (!a.startsWith('material/char')) - (!b.startsWith('material/char')) || cmp(bs(a), bs(b)))[0];
  }

  function colorMaps(packs) {
    return packs.once('sim_colormaps', async () => {
      const d = await packs.read('db/colortable.data');
      const out = new Map();
      if (!d) return out;
      const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
      const schema = dv.getUint32(16, true), poolSize = dv.getUint32(20, true), dataSize = dv.getUint32(24, true);
      const pool = 16 + schema, records = pool + poolSize;
      for (let i = 0; i < Math.floor(dataSize / 72); i++) {
        const at = records + 72 * i;
        if (at + 72 > d.length) break;
        const id = dv.getUint32(at, true), name = dv.getInt32(at + 4, true);
        if (name < 0 || name >= poolSize) break;
        const path = cstr(d, pool + name, d.length - pool - name).toLowerCase().replace(/\\/g, '/');
        if (!path.startsWith('data/color/')) break;
        out.set(id, path.slice(5));
      }
      return out;
    });
  }

  async function dyeOf(packs, slot, value) {
    const out = { slot, color: null, rgb: null, presets: [] };
    if (!/^\d+$/.test(String(value || ''))) return out;
    out.color = +value;
    const path = (await colorMaps(packs)).get(out.color);
    const raw = path && await packs.once('raw:' + path, () => packs.read(path));
    if (!raw || raw.length < 4) return out;
    const hex = (p) => '#' + (raw[p * 4 + 3] ? [2, 1, 0] : [0, 1, 2]).map((c) => raw[p * 4 + c].toString(16).padStart(2, '0')).join('');
    out.rgb = hex(0);
    const pixels = raw.length >> 2;
    for (let i = 0; i < 64 && out.presets.length < 16; i++) {
      const c = hex(Math.floor(i * pixels / 64));
      if (!out.presets.includes(c)) out.presets.push(c);
    }
    return out;
  }

  function sysPalette(packs) {
    return packs.once('sim_syspalette', async () => {
      const t = await packs.text('db/color.xml');
      const out = new Map();
      for (const m of (t || '').matchAll(/<MabiSysPalette\s[^>]*?number="(\d+)"\s+RGB="(\w+)"/g)) {
        out.set(+m[1], hexColor(m[2]));
      }
      return out;
    });
  }

  // ======================================================================================
  // Visibility & Seam Welding (exact client rules from viewer3d.js)
  // ======================================================================================

  const HEAD_ROWS = {
    '01': ['x1', 'f1', 'h1'], '02': ['x1', 'f1', 'h2'], '03': ['x1', 'f2', 'h3'], '04': ['x1', 'f3', 'h4'],
    '05': ['x1', 'f4', ''],   '06': ['x1', 'f1', 'h6'], '07': ['x1', 'f2', ''],   '08': ['x1', 'f1', ''],
    '53': ['y1', 'f2', 'h3'], '54': ['y1', 'f3', 'h4'], '55': ['y1', 'f4', ''],
  };
  const headStates = (wearType) => (HEAD_ROWS[String(parseInt(wearType, 10) || 1).padStart(2, '0')] || HEAD_ROWS['01']).filter(Boolean);

  function pickSubgroups(parts, states, size) {
    const want = new Set(['', ...states]);
    const chosen = new Set();
    for (const s of want) {
      let first = Infinity;
      for (const p of parts) if (p.sub >= 0 && p.key1 === s && p.key2 === size && p.sub < first) first = p.sub;
      if (first < Infinity) chosen.add(first);
    }
    return parts.map((p) => (p.sub >= 0 ? chosen.has(p.sub) : want.has(p.key1)));
  }

  // Exact MabiPro Pleione.dll!FUN_638e622b slot priority table:
  // Default=0, Clothes/Robe=1, Head/Gloves/Shoes=2, Face/Hair/Set1 Weapons=3, Set2 Weapons=4
  // Pockets: 0 Body, 3 Face, 4 Hair, 5 Clothes, 6 Gloves, 7 Shoes, 8 Head, 9 Robe/Wings,
  //          10 Right I, 12 Left I, 11 Right II, 13 Left II, 48 Face Acc, 90 Tail
  const PRIORITY = { 0: 0, 5: 1, 9: 1, 8: 2, 6: 2, 7: 2, 3: 3, 4: 3, 10: 3, 12: 3, 11: 4, 13: 4, 48: 3, 90: 2 };

  // Distinguish full-body robes (Attr_Type=12 with torso/leg meshes) from wings / back-only accessories
  // placed in pocket 9 (477 wing items have Attr_Type=1 and zero torso/leg meshes; they must NOT hide
  // clothes or force glove_size/shoes_size to 'l'!).
  function isFullBodyRobe(g, parts) {
    if (!g || g.pocket !== 9) return false;
    const cat = (g.category || '').toLowerCase();
    if (cat.includes('/wing/') || cat.includes('/wings/') || (g.xml || '').includes('spread_wing_mesh')) return false;
    if (String(g.attrType || '') !== '12' && !cat.includes('/robe/') && !cat.includes('/mantle/') && !cat.includes('/cloak/')) return false;
    return !!(parts && parts.some((p) => /^(body|chest|leg1l|leg1r|leg2l|leg2r)$/.test(p.boneKey || '')));
  }

  function hasBodyCoverage(parts) {
    return !!(parts && parts.some((p) => /^(body|chest|leg1l|leg1r|leg2l|leg2r|arm1l|arm1r)$/.test(p.boneKey || '')));
  }

  // Exact MabiPro Pleione.dll!FUN_638e6976 (glove_size, which=0) & FUN_638e6a72 (shoes_size, which=1):
  // - Full-body robe: XML glove_size / shoes_size if present, else 'l' (DAT_63dc4c58).
  // - Clothes/Armor: App_WearType char 0 (glove) / char 1 (shoes), normalizing leading 'b' on C4
  //   3-char tags like 'bss'/'bsl' and ignoring trailing 'h' on 'ssh'/'slh'/'llh'/'lsh'.
  // - Default: 's'.
  function wornSize(model, which, fullRobe) {
    if (fullRobe) {
      const decXml = decodeEntities(fullRobe.xml || '');
      const m = new RegExp((which ? 'shoes' : 'glove') + '_size\\s*=\\s*"?([sml])', 'i').exec(decXml);
      return m ? m[1].toLowerCase() : 'l';
    }
    const clothes = model.groups.find((g) => g.pocket === 5);
    let t = clothes && (clothes.wearType || '').trim().toLowerCase();
    if (t && /^b[sml]{2}/.test(t)) t = t.slice(1);
    const ch = t && t[which];
    return ch && /^[sml]$/.test(ch) ? ch : 's';
  }

  function resolveEffectiveSize(parts, requestedSize) {
    if (!requestedSize) return '';
    const avail = new Set();
    for (const p of parts) if (p.sub >= 0) avail.add(p.key2);
    if (!avail.size || avail.has(requestedSize)) return requestedSize;
    for (const fb of ['s', 'm', 'l', '']) if (avail.has(fb)) return fb;
    return requestedSize;
  }

  function raceVisibility(model) {
    const G = model.groups, giant = /giant/i.test(model.framework || '');
    const activeSet = model.activeWeaponSet === 1 ? 1 : 0;
    const activeR = activeSet === 1 ? 11 : 10;
    const activeL = activeSet === 1 ? 13 : 12;
    const inactiveR = activeSet === 1 ? 10 : 11;
    const inactiveL = activeSet === 1 ? 12 : 13;
    const holds = {
      r: G.some((g) => g.pocket === activeR),
      l: G.some((g) => g.pocket === activeL),
    };
    const byGroup = new Map();
    model.parts.forEach((p) => { if (!byGroup.has(p.group)) byGroup.set(p.group, []); byGroup.get(p.group).push(p); });

    const robeIdx = G.findIndex((g) => g.pocket === 9);
    const fullRobe = robeIdx >= 0 && isFullBodyRobe(G[robeIdx], byGroup.get(robeIdx)) ? G[robeIdx] : null;
    const clothesIdx = G.findIndex((g) => g.pocket === 5);
    const hasClothes = clothesIdx >= 0 && hasBodyCoverage(byGroup.get(clothesIdx));
    const hoodActive = !!(fullRobe && model.hoodUp);
    const hat = !hoodActive ? G.find((g) => g.pocket === 8) : null;

    const hiddenWeaponPockets = new Set();
    const hasCat = (g, re) => !!(g && re.test(g.category || ''));
    const gActR = G.find((g) => g.pocket === activeR);
    const gActL = G.find((g) => g.pocket === activeL);
    const gInactR = G.find((g) => g.pocket === inactiveR);
    const gInactL = G.find((g) => g.pocket === inactiveL);

    // Exact Pleione.dll!FUN_638ea320 (debug FUN_639dd572) backtool conflict hiding:
    // Inspect activeR then activeL, stopping on the first /huge_backtool/|/hide_backtool/.
    // If that first match is /huge_backtool/, hide the first inactive slot (inactiveR then inactiveL)
    // matching /huge_backtool/|/hide_backtool/.
    let activeHasHugeBacktool = false;
    for (const ag of [gActR, gActL]) {
      if (!ag) continue;
      if (hasCat(ag, /\/huge_backtool\//i)) {
        activeHasHugeBacktool = true;
        break;
      }
      if (hasCat(ag, /\/hide_backtool\//i)) break;
    }
    if (activeHasHugeBacktool) {
      for (const ig of [gInactR, gInactL]) {
        if (ig && hasCat(ig, /\/(huge_backtool|hide_backtool)\//i)) {
          hiddenWeaponPockets.add(ig.pocket);
          break;
        }
      }
    }

    // Exact PleioneD.dll!FUN_639dd9af: non-Giant inactive set with Shield (Attr_Type==11) in inactiveL
    // and 2H weapon in inactiveR hides inactiveR.
    if (!giant && gInactR && gInactL && String(gInactL.attrType) === '11') {
      const rAt = String(gInactR.attrType || '');
      const rIs2H = rAt === '8' || rAt === '10' || hasCat(gInactR, /\/twohand\//i);
      if (rIs2H) hiddenWeaponPockets.add(inactiveR);
    }

    // Exact Pleione.dll!FUN_638e6ea7 & FUN_638e6e20: raised robe hood forces Face='f2', Hair='h3'
    const headRow = hoodActive ? ['f2', 'h3'] : headStates(hat ? hat.wearType : '');
    const common = [
      ...headRow,
      hoodActive ? 'cover' : 'uncover',
      (holds.l || giant ? 'fist' : 'palm') + 'l',
      (holds.r || giant ? 'fist' : 'palm') + 'r',
    ];

    for (const [gi, parts] of byGroup) {
      const g = G[gi];
      // Exact Pleione.dll!FUN_638e5a21 slot hiding rules + inactive weapon backtool/2H+shield hiding:
      // - Slot 0 (Default Body) is unlinked whenever Clothes or a full-body Robe is worn.
      // - Slot 1 (Clothes) is unlinked whenever a full-body Robe is worn.
      // - Slot 2 (Head/Hat) is unlinked when a full-body Robe has its hood up.
      if ((g.pocket === 0 && (hasClothes || fullRobe)) ||
          (g.pocket === 5 && fullRobe) ||
          (g.pocket === 8 && hoodActive) ||
          hiddenWeaponPockets.has(g.pocket)) {
        parts.forEach((p) => { p.visible = false; });
        continue;
      }

      const isActiveWeapon = g.pocket === activeR || g.pocket === activeL;
      const isInactiveWeapon = g.pocket === inactiveR || g.pocket === inactiveL;

      let show;
      if (isInactiveWeapon) {
        // Exact Pleione.dll!FUN_638e71fa + Renderer2.dll!FUN_10110a1f / CMeshGroup::GetMeshGroupStateIndex:
        // Right inactive -> 'e'; Left inactive -> 'le' if Attr_Type == 7 (1H dual-wield), else 'e'.
        // state2 is always '' (never pass common hand states or wornSize, so knuckles/gloved weapons
        // do not render fistl/fistr/palml/palmr or <empty>/s on hands while sheathed).
        // ZERO fallback to subgroup 0: weapons with only 'r' (638 tool PMGs) stay hidden when sheathed.
        const sheathState = g.pocket === inactiveL && String(g.attrType) === '7' ? 'le' : 'e';
        show = pickSubgroups(parts, [sheathState], '');
      } else {
        const states = common.concat(
          g.pocket === activeR ? ['r'] :
          g.pocket === activeL ? [String(g.attrType) === '7' ? 'lr' : 'r'] : []
        );
        // Gloves (6), Shoes (7), and active knuckle/sized weapons (s/m/l key2 subgroups) use wornSize!
        const isSizedWeapon = isActiveWeapon &&
          parts.some((p) => p.sub >= 0 && (p.key2 === 's' || p.key2 === 'm' || p.key2 === 'l'));
        const rawSize = (g.pocket === 6 || isSizedWeapon) ? wornSize(model, 0, fullRobe)
          : g.pocket === 7 ? wornSize(model, 1, fullRobe) : '';
        const size = resolveEffectiveSize(parts, rawSize);
        show = pickSubgroups(parts, states, size);
        if (!show.some(Boolean)) {
          const first = Math.min(...parts.map((p) => (p.sub >= 0 ? p.sub : Infinity)));
          show = parts.map((p) => p.sub === first || (first === Infinity && !p.key1));
        }
      }
      parts.forEach((p, i) => { p.visible = show[i]; });
    }
    const top = new Map();
    model.parts.forEach((p, i) => {
      if (!p.visible) return;
      // Face eye/mouth overlay parts (+6, +7) and Face Accessory (48) / Tail (90) should never be occluded by base head
      const g = G[p.group];
      const isBackWing = g.pocket === 9 && !fullRobe;
      const isWep = g.pocket === 10 || g.pocket === 11 || g.pocket === 12 || g.pocket === 13;
      const k = p.boneKey + '#' + p.part + (g.pocket === 48 ? '#acc' : g.pocket === 90 ? '#tail' : isBackWing ? '#wing' : '');
      const pr = isBackWing ? 2 : (PRIORITY[g.pocket] || 0), cur = top.get(k);
      if (!cur || (cur.isWep && isWep ? pr > cur.pr : pr >= cur.pr)) {
        top.set(k, { i, pr, isWep });
      }
    });
    const keep = new Set([...top.values()].map((x) => x.i));
    model.parts.forEach((p, i) => { if (p.visible && !keep.has(i)) p.visible = false; });
  }

  const WELD = 0.2;
  function linkSeams(model) {
    const parts = model.parts, cell = (v) => Math.floor(v / WELD), grid = new Map(), ids = [];
    parts.forEach((p, pi) => {
      if (!p.visible || p.boneIndex < 0 || !p.weld) return;
      for (let i = 0; i < p.verts; i++) {
        if (!p.weld[i]) continue;
        const x = p.pos[i * 3], y = p.pos[i * 3 + 1], z = p.pos[i * 3 + 2], k = cell(x) + ',' + cell(y) + ',' + cell(z);
        if (!grid.has(k)) grid.set(k, []);
        grid.get(k).push(ids.length);
        ids.push([pi, i, x, y, z]);
      }
    });
    const up = ids.map((_, i) => i);
    const find = (i) => { while (up[i] !== i) { up[i] = up[up[i]]; i = up[i]; } return i; };
    ids.forEach(([pi, , x, y, z], a) => {
      for (let dx = -1; dx <= 1; dx++) for (let dy = -1; dy <= 1; dy++) for (let dz = -1; dz <= 1; dz++) {
        for (const b of grid.get((cell(x) + dx) + ',' + (cell(y) + dy) + ',' + (cell(z) + dz)) || []) {
          if (b <= a || ids[b][0] === pi) continue;
          const q = ids[b], d2 = (q[2] - x) ** 2 + (q[3] - y) ** 2 + (q[4] - z) ** 2;
          if (d2 < WELD * WELD) { const ra = find(a), rb = find(b); if (ra !== rb) up[ra] = rb; }
        }
      }
    });
    const sets = new Map();
    ids.forEach(([pi, i], a) => { const r = find(a); if (!sets.has(r)) sets.set(r, []); sets.get(r).push([pi, i, parts[pi].skin[i], parts[pi].smooth[i]]); });
    model.welds = [...sets.values()].filter((s) => s.length > 1);
  }

  // ======================================================================================
  // Continuous Animation & Body Proportion Scaling
  // ======================================================================================

  function sampleTrack(keys, timeMs) {
    if (!keys || !keys.length) return null;
    if (keys.length === 1 || timeMs <= keys[0].time) return { pos: keys[0].pos, rot: keys[0].rot };
    const last = keys[keys.length - 1];
    if (timeMs >= last.time) return { pos: last.pos, rot: last.rot };
    // Binary search for bracket
    let lo = 0, hi = keys.length - 1;
    while (lo + 1 < hi) {
      const mid = (lo + hi) >> 1;
      if (keys[mid].time <= timeMs) lo = mid; else hi = mid;
    }
    const a = keys[lo], b = keys[hi];
    const span = b.time - a.time;
    const t = span > 0 ? (timeMs - a.time) / span : 0;
    return {
      pos: [
        a.pos[0] + (b.pos[0] - a.pos[0]) * t,
        a.pos[1] + (b.pos[1] - a.pos[1]) * t,
        a.pos[2] + (b.pos[2] - a.pos[2]) * t,
      ],
      rot: quatSlerp(a.rot, b.rot, t),
    };
  }

  // Bone groups for Mabinogi body proportions (ScaleHeight, ScaleFatness, ScaleUpper, ScaleLower)
  const UPPER_BONES = /^(chest|spine|clavicle|shoulder|arm|forearm|upperarm|rib)/;
  const LOWER_BONES = /^(pelvis|hip|thigh|leg|calf|skirt)/;
  const HEAD_BONES = /^(head|neck)/;

  function boneScaleFor(key, scales) {
    if (!scales) return null;
    const fat = scales.fatness != null ? scales.fatness : 1;
    const up = scales.upper != null ? scales.upper : 1;
    const lo = scales.lower != null ? scales.lower : 1;
    if (Math.abs(fat - 1) < 0.005 && Math.abs(up - 1) < 0.005 && Math.abs(lo - 1) < 0.005) return null;
    if (HEAD_BONES.test(key)) return null; // keep head crisp & un-squished
    let girth = 1 + (fat - 1) * 0.45;
    if (UPPER_BONES.test(key)) girth *= 1 + (up - 1) * 0.35;
    else if (LOWER_BONES.test(key)) girth *= 1 + (lo - 1) * 0.35;
    return girth;
  }

  function poseMatricesAt(bones, tracks, timeMs, scales, worldOut) {
    const own = tracks && tracks.length <= bones.length + 1;
    const height = (scales && scales.height != null) ? scales.height : 1;
    const world = new Array(bones.length);
    const out = new Array(bones.length);

    for (let i = 0; i < bones.length; i++) {
      const b = bones[i];
      let local = b.local;
      if (tracks && tracks[i] && tracks[i].length) {
        const k = sampleTrack(tracks[i], timeMs);
        if (k) {
          let [x, y, z, w] = k.rot;
          const l = Math.hypot(x, y, z, w) || 1;
          x /= -l; y /= -l; z /= -l; w /= l;
          const t = own ? k.pos : [b.local[3], b.local[7], b.local[11]];
          local = new Float64Array([
            1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), t[0],
            2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), t[1],
            2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), t[2],
            0, 0, 0, 1,
          ]);
        }
      }
      world[i] = b.parent >= 0 && world[b.parent] ? mul4(world[b.parent], local) : local;

      // Apply local bone girth scaling without propagating distortion down to hands/weapons
      let wMat = world[i];
      const girth = boneScaleFor(b.key, scales);
      if (girth && Math.abs(girth - 1) >= 0.005) {
        const sMat = new Float64Array([
          1, 0, 0, 0,
          0, girth, 0, 0,
          0, 0, girth, 0,
          0, 0, 0, 1,
        ]);
        wMat = mul4(wMat, sMat);
      }

      if (worldOut) {
        if (Math.abs(height - 1) >= 0.002) {
          const hw = new Float64Array(wMat);
          const h = height;
          hw[0] *= h; hw[1] *= h; hw[2] *= h; hw[3] *= h;
          hw[4] *= h; hw[5] *= h; hw[6] *= h; hw[7] *= h;
          hw[8] *= h; hw[9] *= h; hw[10] *= h; hw[11] *= h;
          worldOut[i] = hw;
        } else {
          worldOut[i] = wMat;
        }
      }

      const skin = mul4(wMat, b.invWorld);
      if (Math.abs(height - 1) >= 0.002) {
        // Scale whole character uniformly by height around floor (y = 0)
        // Slight head preservation like Mabinogi's age scaling (younger chars have slightly larger relative head)
        const h = height;
        skin[0] *= h; skin[1] *= h; skin[2] *= h; skin[3] *= h;
        skin[4] *= h; skin[5] *= h; skin[6] *= h; skin[7] *= h;
        skin[8] *= h; skin[9] *= h; skin[10] *= h; skin[11] *= h;
      }
      out[i] = skin;
    }
    return out;
  }

  // ======================================================================================
  // Dye Slot Detection & D3D9 Render State Mapping (exact MabiWiki shader)
  // ======================================================================================

  function slotOf(colormap) {
    const c = (colormap || '').toLowerCase();
    if (c === 'skin' || c === 'hair' || c === 'eye') return c;
    const m = /(\d)/.exec(c);
    const n = m ? +m[1] : 0;
    return n >= 1 && n <= 3 ? n : 0;
  }

  // Exact Pleione.dll!FUN_638e637b + FUN_638e9416: C4 items use col4..col7 from XML (or #808080 for c4/s4/g4/h4 when App_UseC4Layer=true).
  function extraColorSlotOf(colormap) {
    const m = /(\d)/.exec((colormap || '').toLowerCase());
    const n = m ? +m[1] : 0;
    return n >= 4 ? n : 0;
  }

  function parseExtraColors(xml) {
    if (!xml || !/\bcol[4-9]\b/i.test(xml)) return null;
    const xa = attrs(decodeEntities(xml));
    const out = {};
    let any = false;
    for (let n = 4; n <= 9; n++) {
      const v = (xa['col' + n] || '').trim().replace(/^0x/i, '');
      if (v.length >= 6 && /^[0-9a-f]+$/i.test(v)) {
        out[n] = '#' + v.slice(-6).toLowerCase();
        any = true;
      }
    }
    return any ? out : null;
  }

  const FIXED = { 0: '#ffffff', skin: '#f2d4c0', hair: '#4a3525', eye: '#3b6ea5' };
  const OPS = { ADDSIGNED: 0, MODULATE2X: 1, MODULATE: 2, SELECTARG1: 3, MODULATE4X: 4, ADD: 5 };

  function applyRS(T, mat, rs) {
    const F = {
      ZERO: T.ZeroFactor, ONE: T.OneFactor, SRCCOLOR: T.SrcColorFactor, INVSRCCOLOR: T.OneMinusSrcColorFactor,
      SRCALPHA: T.SrcAlphaFactor, INVSRCALPHA: T.OneMinusSrcAlphaFactor, DESTALPHA: T.DstAlphaFactor,
      INVDESTALPHA: T.OneMinusDstAlphaFactor, DESTCOLOR: T.DstColorFactor, INVDESTCOLOR: T.OneMinusDstColorFactor,
      SRCALPHASAT: T.SrcAlphaSaturateFactor || 210,
    };
    const E = { ADD: T.AddEquation, SUBTRACT: T.SubtractEquation, REVSUBTRACT: T.ReverseSubtractEquation, MIN: T.MinEquation, MAX: T.MaxEquation };
    if (!rs) return;
    mat.side = rs.cull === 'CW' ? T.FrontSide : rs.cull === 'CCW' ? T.BackSide : T.DoubleSide;
    mat.depthTest = rs.ztest;
    mat.depthWrite = rs.zwrite;
    mat.alphaTest = rs.alphatest || 0;
    if (rs.blend) {
      mat.transparent = true;
      mat.blending = T.CustomBlending;
      mat.blendSrc = F[rs.blend[0]] || T.SrcAlphaFactor;
      mat.blendDst = F[rs.blend[1]] || T.OneMinusSrcAlphaFactor;
      mat.blendEquation = E[rs.blend[2]] || T.AddEquation;
    } else {
      mat.transparent = false;
      mat.blending = T.NormalBlending;
    }
  }

  // ======================================================================================
  // Mesh Loading & Character Assembly
  // ======================================================================================

  async function loadTexture(packs, bases, mats, name) {
    return packs.once('sim_tex:' + name.toLowerCase(), async () => {
      const path = findDds(bases, name);
      if (!path) return { image: null, info: null };
      const data = await packs.read(path);
      const img = data ? decodeDds(data) : null;
      return { image: img, info: { path, fmt: img ? img.fmt : null, rs: renderState(mats, name) } };
    });
  }

  async function loadGloss(packs, bases, name) {
    return packs.once('sim_gloss:' + name.toLowerCase(), async () => {
      const list = bases.dds.get(name.toLowerCase()) || [];
      const path = list.find((p) => p.includes('/glossmap/')) || list[0];
      if (!path) return null;
      const data = await packs.read(path);
      return data ? decodeDds(data) : null;
    });
  }

  async function loadFaceAtlas(packs, kind) {
    return packs.once('sim_faceatlas:' + kind, async () => {
      const data = await packs.read('material/char/face/' + kind + '.dds');
      return data ? decodeDds(data) : null;
    });
  }

  // Exact MabiPro Pleione.dll!FUN_638ece35 + Renderer2.dll!FUN_100ad67f(16, 32, 4, 32, idx) cell lookup:
  // eye.dds (1024x1024, 16x32 cells of 64x32) is split into two blocks:
  //   idx < 128  (32*4): left 4 columns  -> col = idx % 4, row = floor(idx / 4)
  //   idx >= 128:        right 12 columns -> col = ((idx - 128) % 12) + 4, row = floor((idx - 128) / 12)
  // mouth.dds (256x512, 8x16 cells of 32x32) is standard 8-column row-major:
  //   col = idx % 8, row = floor(idx / 8)
  function sliceFaceAtlasCell(atlas, kind, idx) {
    const cw = kind === 'eye' ? 64 : 32;
    const ch = 32;
    if (!atlas || atlas.w < cw || atlas.h < ch || idx < 0) return null;
    const cols = Math.floor(atlas.w / cw);
    const rows = Math.floor(atlas.h / ch);
    let col, row;
    if (kind === 'eye') {
      if (idx < rows * 4) {
        col = idx % 4;
        row = Math.floor(idx / 4);
      } else {
        const rem = idx - rows * 4;
        const rightCols = Math.max(1, cols - 4);
        col = (rem % rightCols) + 4;
        row = Math.floor(rem / rightCols);
      }
    } else {
      col = idx % cols;
      row = Math.floor(idx / cols);
    }
    if (col < 0 || col >= cols || row < 0 || row >= rows) return null;
    const px = new Uint8Array(cw * ch * 4);
    const x0 = col * cw, y0 = row * ch;
    let hasOpaque = false;
    for (let y = 0; y < ch; y++) {
      const srcOff = ((y0 + y) * atlas.w + x0) * 4;
      const dstOff = y * cw * 4;
      px.set(atlas.px.subarray(srcOff, srcOff + cw * 4), dstOff);
      if (!hasOpaque) {
        for (let x = 3; x < cw * 4; x += 4) { if (px[dstOff + x] > 16) { hasOpaque = true; break; } }
      }
    }
    return hasOpaque ? { w: cw, h: ch, px } : null;
  }

  // uvMode: 'atlas' for legacy G1-G13 faces whose UVs live in [0..1/16]x[0..1/32] (eye) or [0..1/8]x[0..1/16]
  // (mouth) and sample eye.dds / mouth.dds via tas_slidegrid; 'full' for C4 faces with [0..1] UVs that sample
  // individual eye_<idx>.dds / mouth_<idx>.dds files.
  async function loadFaceOverlayTex(packs, mats, kind, texIdx, uvMode) {
    const mode = uvMode === 'full' ? 'full' : 'atlas';
    const key = kind + '_' + mode + '_' + texIdx;
    const filePath = 'material/char/face/' + kind + '_' + texIdx + '.dds';
    return packs.once('sim_facetex:' + key, async () => {
      const rs = renderState(mats, kind) || renderState(mats, 'eye');
      if (mode === 'full') {
        const data = await packs.read(filePath);
        const img = data ? decodeDds(data) : null;
        const isSingleTile = img && (kind === 'eye' ? (img.w <= 128 && img.h <= 64) : (img.w <= 64 && img.h <= 64));
        if (isSingleTile) return { image: img, info: { path: filePath, fmt: img.fmt, rs } };
      }
      const atlas = await loadFaceAtlas(packs, kind);
      const cell = sliceFaceAtlasCell(atlas, kind, texIdx);
      if (cell) {
        return { image: cell, info: { path: 'material/char/face/' + kind + '.dds#' + texIdx, fmt: atlas.fmt, rs } };
      }
      // Fallback if index isn't in atlas: try individual eye_<idx>.dds / mouth_<idx>.dds, then atlas cell 0
      const data = await packs.read(filePath);
      const img = data ? decodeDds(data) : null;
      if (img && (kind === 'eye' ? (img.w <= 128 && img.h <= 64) : (img.w <= 64 && img.h <= 64))) {
        return { image: img, info: { path: filePath, fmt: img.fmt, rs } };
      }
      const fallback = sliceFaceAtlasCell(atlas, kind, 0);
      return { image: fallback || img, info: { path: 'material/char/face/' + kind + '.dds#0', fmt: atlas ? atlas.fmt : null, rs } };
    });
  }

  async function convertMesh(packs, path, skel, out) {
    const d = await packs.read(path);
    if (!d) return null;
    const { parts, dv } = parsePmg(d);
    const meshes = [];
    let hidden = 0;
    const keyOf = (m) => (skel ? boneKey(skel, m.bone) ?? (m.joint ? boneKey(skel, m.joint) : null) : null);

    for (const m of parts) {
      const key = keyOf(m);
      if ((skel && key == null) || !m.linked || /footsteps/i.test(m.bone)) { hidden++; continue; }
      const n = m.vertexCount;
      const pos = new Float32Array(n * 3), nrm = new Float32Array(n * 3), uv = new Float32Array(n * 2), col = new Uint8Array(n * 4);
      const X = skel ? mul4(skel.get(key), Float64Array.from(m.minor)) : Float64Array.from(m.minor);
      if (!X.every(Number.isFinite) || (m.texture && /[^\x20-\x7e]/.test(m.texture))) { hidden++; continue; }
      for (let i = 0; i < n; i++) {
        const at = m.vertexAt + i * 36;
        const x = dv.getFloat32(at, true), y = dv.getFloat32(at + 4, true), z = dv.getFloat32(at + 8, true);
        const nx = dv.getFloat32(at + 12, true), ny = dv.getFloat32(at + 16, true), nz = dv.getFloat32(at + 20, true);
        pos[i * 3] = X[0] * x + X[1] * y + X[2] * z + X[3];
        pos[i * 3 + 1] = X[4] * x + X[5] * y + X[6] * z + X[7];
        pos[i * 3 + 2] = X[8] * x + X[9] * y + X[10] * z + X[11];
        const qx = X[0] * nx + X[1] * ny + X[2] * nz;
        const qy = X[4] * nx + X[5] * ny + X[6] * nz;
        const qz = X[8] * nx + X[9] * ny + X[10] * nz;
        const l = Math.max(1e-6, Math.hypot(qx, qy, qz));
        nrm[i * 3] = qx / l; nrm[i * 3 + 1] = qy / l; nrm[i * 3 + 2] = qz / l;
        const c = dv.getUint32(at + 24, true);
        col[i * 4] = (c >>> 16) & 255; col[i * 4 + 1] = (c >>> 8) & 255; col[i * 4 + 2] = c & 255; col[i * 4 + 3] = c >>> 24;
        uv[i * 2] = dv.getFloat32(at + 28, true); uv[i * 2 + 1] = dv.getFloat32(at + 32, true);
      }
      const tri = [];
      for (let i = 0; i < m.faces.length; i += 3) {
        if (m.faces[i] < n && m.faces[i + 1] < n && m.faces[i + 2] < n) tri.push(m.faces[i], m.faces[i + 1], m.faces[i + 2]);
      }
      if (m.texture && !(m.texture in out.textures)) {
        const t = await loadTexture(packs, out.bases, out.mats, m.texture);
        out.textures[m.texture] = t.image;
        out.texinfo[m.texture] = t.info;
        const g = t.info && t.info.rs && t.info.rs.gloss;
        if (g && !(('gloss:' + g) in out.textures)) out.textures['gloss:' + g] = await loadGloss(packs, out.bases, g);
      }
      const mesh = {
        name: m.name, bone: m.bone, boneKey: key, minor: Float64Array.from(m.minor), stat: m.stat, part: m.part, colormap: m.colormap, texture: m.texture,
        key1: m.key1, key2: m.key2, sub: m.sub, alpha: !!m.alpha,
        pos, nrm, uv, col, idx: Uint16Array.from(tri), verts: n, tris: tri.length / 3,
        skin: new Float32Array(n).fill(-1), weld: new Uint8Array(n), smooth: new Uint8Array(n),
      };
      for (let k = 0; k < m.skinCount; k++) {
        const at = m.skinAt + 16 * k, v = dv.getUint16(at, true);
        if (v >= n) continue;
        mesh.skin[v] = dv.getFloat32(at + 8, true);
        mesh.weld[v] = dv.getInt32(at + 4, true) === 0 ? 1 : 0;
        mesh.smooth[v] = dv.getInt32(at + 12, true) ? 1 : 0;
      }
      meshes.push(mesh);
    }
    return { file: path, meshes, hidden };
  }

  // Preferred item mesh fields for a player race (Giant faces 8900+ and hairs 8001+ use File_MaleMesh/File_FemaleMesh!)
  function itemFieldsFor(framework, gender, allowCrossRace) {
    const f = (framework || '').toLowerCase(), female = gender === '1' || /female/.test(f);
    let primary;
    if (/giant/.test(f)) {
      primary = female
        ? ['File_FemaleGiantMesh', 'File_GiantMesh', 'File_FemaleMesh', 'File_MaleMesh']
        : ['File_GiantMesh', 'File_MaleMesh', 'File_FemaleGiantMesh', 'File_FemaleMesh'];
    } else {
      primary = female ? ['File_FemaleMesh', 'File_MaleMesh'] : ['File_MaleMesh', 'File_FemaleMesh'];
    }
    if (!allowCrossRace) return primary;
    const all = [...primary, 'File_FemaleMesh', 'File_MaleMesh', 'File_FemaleGiantMesh', 'File_GiantMesh', 'File_FieldMesh'];
    return [...new Set(all)];
  }

  function folderHintForField(field) {
    if (field === 'File_FemaleMesh') return '/female/';
    if (field === 'File_MaleMesh') return '/male/';
    if (field === 'File_FemaleGiantMesh') return '/giant/female/';
    if (field === 'File_GiantMesh') return '/giant/';
    return '';
  }

  // ======================================================================================
  // Item Visual Effects Engine (<meshdesc> paired XML + gfx/fx/effect/*.xml)
  // ======================================================================================

  function parseVec3(str, def) {
    if (!str) return def || [0, 0, 0];
    const p = str.trim().split(/\s+/).map(Number);
    return [Number.isFinite(p[0]) ? p[0] : 0, Number.isFinite(p[1]) ? p[1] : 0, Number.isFinite(p[2]) ? p[2] : 0];
  }

  function parseArgbHex(str) {
    const s = (str || '').trim().replace(/^0x/i, '');
    if (s.length === 8) {
      const n = parseInt(s, 16);
      return [((n >>> 16) & 255) / 255, ((n >>> 8) & 255) / 255, (n & 255) / 255, ((n >>> 24) & 255) / 255];
    }
    if (s.length === 6) {
      const n = parseInt(s, 16);
      return [((n >>> 16) & 255) / 255, ((n >>> 8) & 255) / 255, (n & 255) / 255, 1];
    }
    return [1, 1, 1, 1];
  }

  function axisAngleMat3(axis, deg) {
    const rad = (deg || 0) * Math.PI / 180;
    const len = Math.hypot(axis[0], axis[1], axis[2]);
    if (!rad || len < 1e-6) return [1, 0, 0, 0, 1, 0, 0, 0, 1];
    const x = axis[0] / len, y = axis[1] / len, z = axis[2] / len;
    const c = Math.cos(rad), s = Math.sin(rad), t = 1 - c;
    return [
      t * x * x + c,     t * x * y - s * z, t * x * z + s * y,
      t * x * y + s * z, t * y * y + c,     t * y * z - s * x,
      t * x * z - s * y, t * y * z + s * x, t * z * z + c,
    ];
  }

  function parseMeshDesc(xmlText) {
    const effects = [];
    const uvScrolls = [];
    if (!xmlText) return { effects, uvScrolls };

    // Parse <Texture name="..." tas_classname="tas_uvscroll" u_speed="..." v_speed="..." />
    for (const tm of xmlText.matchAll(/<Texture\b([^>]*)\/?>/gi)) {
      const a = attrs(tm[1]);
      if ((a.tas_classname || '').toLowerCase().includes('uvscroll') && a.name) {
        const uSpeed = +(a.u_speed || 0) || 0;
        const vSpeed = +(a.v_speed || 0) || 0;
        if (uSpeed || vSpeed) uvScrolls.push({ name: a.name.trim().toLowerCase(), uSpeed, vSpeed });
      }
    }

    if (xmlText.includes('<Effect')) {
      const pushEffect = (em) => {
        const a = attrs(em[1]);
        if (!a.effect_name || a.manual_start_only === 'true') return;
        const rotAxis = parseVec3(a.rot_axis, [0, 0, 0]);
        const rotAngle = +(a.rot_angle || 0) || 0;
        const rawSlot = a.slot != null && String(a.slot).trim() !== '' ? parseInt(a.slot, 10) : 0;
        const slot = Number.isFinite(rawSlot) ? rawSlot : 0;
        effects.push({
          effectName: a.effect_name.trim(),
          parent: (a.parent || 'com').trim(),
          slot,
          offset: parseVec3(a.offset, [0, 0, 0]),
          rotMat: axisAngleMat3(rotAxis, rotAngle),
          align: (a.align || '').toLowerCase(),
        });
      };
      const reGroup = /<EffectGroup\b([^>]*)>([\s\S]*?)<\/EffectGroup>/gi;
      let gm;
      let foundGroup = false;
      while ((gm = reGroup.exec(xmlText)) !== null) {
        foundGroup = true;
        const ga = attrs(gm[1]);
        if (ga.play === '0') continue;
        for (const em of gm[2].matchAll(/<Effect\b([^>]*)\/?>/gi)) pushEffect(em);
      }
      if (!foundGroup) {
        for (const em of xmlText.matchAll(/<Effect\b([^>]*)\/?>/gi)) pushEffect(em);
      }
    }
    return { effects, uvScrolls };
  }

  function parseScalarCtrl(block, tag, defVal) {
    const m = new RegExp('<' + tag + '\\b([^>]*)>([^<]*)</' + tag + '>', 'i').exec(block);
    if (!m) return { base: defVal, min: 1, max: 1, variance: false };
    const a = attrs(m[1]);
    const nums = m[2].trim().split(/\s+/).map(Number).filter(Number.isFinite);
    // Format is "time0 val0 time1 val1 ..." — pick first value (nums[1]) if present
    const base = nums.length >= 2 ? nums[1] : (nums.length === 1 ? nums[0] : defVal);
    return {
      base,
      variance: a.variance === '1',
      min: Number.isFinite(+a.min) ? +a.min : 1,
      max: Number.isFinite(+a.max) ? +a.max : 1,
    };
  }

  function sampleCtrl(c) {
    if (!c) return 0;
    if (!c.variance) return c.base;
    const f = c.min + Math.random() * (c.max - c.min);
    return c.base * f;
  }

  function parseFloatCurve(block, tag) {
    const m = new RegExp('<' + tag + '\\b[^>]*>([^<]*)</' + tag + '>', 'i').exec(block);
    if (!m) return null;
    const nums = m[1].trim().split(/\s+/).map(Number).filter(Number.isFinite);
    const pts = [];
    for (let i = 0; i + 1 < nums.length; i += 2) pts.push({ t: nums[i], v: nums[i + 1] });
    pts.sort((a, b) => a.t - b.t);
    return pts.length ? pts : null;
  }

  function parseColorCurve(block, tag) {
    const m = new RegExp('<' + tag + '\\b[^>]*>([^<]*)</' + tag + '>', 'i').exec(block);
    if (!m) return null;
    const toks = m[1].trim().split(/\s+/).filter(Boolean);
    const pts = [];
    for (let i = 0; i + 1 < toks.length; i += 2) {
      const t = Number(toks[i]);
      if (!Number.isFinite(t)) continue;
      const rgba = parseArgbHex(toks[i + 1]);
      pts.push({ t, r: rgba[0], g: rgba[1], b: rgba[2], a: rgba[3] });
    }
    pts.sort((a, b) => a.t - b.t);
    return pts.length ? pts : null;
  }

  function evalFloatCurve(pts, t, def) {
    if (!pts || !pts.length) return def;
    if (t <= pts[0].t) return pts[0].v;
    const last = pts[pts.length - 1];
    if (t >= last.t) return last.v;
    for (let i = 0; i + 1 < pts.length; i++) {
      if (t <= pts[i + 1].t) {
        const span = pts[i + 1].t - pts[i].t;
        const f = span > 0 ? (t - pts[i].t) / span : 0;
        return pts[i].v + (pts[i + 1].v - pts[i].v) * f;
      }
    }
    return last.v;
  }

  function evalColorCurve(pts, t, out) {
    if (!pts || !pts.length) { out[0] = 1; out[1] = 1; out[2] = 1; out[3] = 1; return; }
    if (t <= pts[0].t) { out[0] = pts[0].r; out[1] = pts[0].g; out[2] = pts[0].b; out[3] = pts[0].a; return; }
    const last = pts[pts.length - 1];
    if (t >= last.t) { out[0] = last.r; out[1] = last.g; out[2] = last.b; out[3] = last.a; return; }
    for (let i = 0; i + 1 < pts.length; i++) {
      if (t <= pts[i + 1].t) {
        const a = pts[i], b = pts[i + 1];
        const span = b.t - a.t;
        const f = span > 0 ? (t - a.t) / span : 0;
        out[0] = a.r + (b.r - a.r) * f;
        out[1] = a.g + (b.g - a.g) * f;
        out[2] = a.b + (b.b - a.b) * f;
        out[3] = a.a + (b.a - a.a) * f;
        return;
      }
    }
    out[0] = last.r; out[1] = last.g; out[2] = last.b; out[3] = last.a;
  }

  function parseTextureTag(block) {
    const m = /<Texture\b([^>]*)\/?>/i.exec(block);
    if (!m) return null;
    const a = attrs(m[1]);
    const name = (a.texture || '').trim().toLowerCase();
    if (!name) return null;
    const tas = (a.tas_classname || '').toLowerCase();
    const cols = Math.max(1, +(a.column || 1) || 1);
    const rows = Math.max(1, +(a.row || 1) || 1);
    if (tas.includes('dynamicgrid')) {
      const tw = Math.max(1, +(a.tex_width || 512) || 512);
      const th = Math.max(1, +(a.tex_height || 512) || 512);
      const rw = Math.max(1, +(a.width || tw) || tw);
      const rh = Math.max(1, +(a.height || th) || th);
      const cw = rw / cols;
      const ch = rh / rows;
      const ox = +(a.x || 0) || 0;
      const oy = +(a.y || 0) || 0;
      const fps = Math.max(0, +(a.ani_loop_per_sec || 0) || 0);
      return {
        name, mode: 'dyn', cols, rows,
        u0: ox / tw, v0: oy / th, du: cw / tw, dv: ch / th,
        aspect: Math.min(2.5, Math.max(0.4, ch / Math.max(1e-3, cw))),
        fps, randomFrame: +(a.ani_start_frame || 0) < 0,
      };
    }
    if (tas.includes('grid')) {
      const gx = +(a.x || 0) || 0;
      const gy = +(a.y || 0) || 0;
      return {
        name, mode: 'grid', cols, rows,
        u0: gx / cols, v0: gy / rows, du: 1 / cols, dv: 1 / rows,
        aspect: 1, fps: 0, randomFrame: false,
      };
    }
    return { name, mode: 'full', cols: 1, rows: 1, u0: 0, v0: 0, du: 1, dv: 1, aspect: 1, fps: 0, randomFrame: false };
  }

  function parseEmitterXmlBlock(block) {
    const moveM = /<EmitterShapeMove\b[^>]*>([^<]*)<\/EmitterShapeMove>/i.exec(block);
    let moveOffset = [0, 0, 0];
    if (moveM) {
      const nums = moveM[1].trim().split(/\s+/).map(Number).filter(Number.isFinite);
      if (nums.length >= 4) moveOffset = [nums[1], nums[2], nums[3]];
    }
    const shapeM = /<EmitterShape\b([^>]*)(?:\/>|>([^<]*)<\/EmitterShape>)/i.exec(block);
    let shape = { kind: 'point', radius: 0, rad3: [0, 0, 0], areaType: 1, width: 0, height: 0, points: null, segLens: null, totalLen: 0, pos: [0, 0, 0] };
    if (shapeM) {
      const sa = attrs(shapeM[1]);
      const cls = (sa.classname || '').toLowerCase();
      const bodyText = (shapeM[2] || '').trim();
      const kind = cls.includes('circle') ? 'circle' : cls.includes('line') ? 'line' : cls.includes('rect') ? 'rect'
        : cls.includes('hemisphere') ? 'hemisphere' : cls.includes('sphere') ? 'sphere' : 'point';
      const rNums = (sa.radius || '').trim().split(/\s+/).map(Number).filter(Number.isFinite);
      const rad = rNums.length ? rNums[0] : 0;
      const rad3 = rNums.length >= 3 ? [rNums[0], rNums[1], rNums[2]] : [rad, rad, rad];
      const szNums = (sa.size || '').trim().split(/\s+/).map(Number).filter(Number.isFinite);
      const width = szNums.length >= 1 ? szNums[0] : (+(sa.width || sa.x || 0) || 0);
      const height = szNums.length >= 2 ? szNums[1] : (+(sa.height || sa.y || 0) || width);
      let points = null, segLens = null, totalLen = 0;
      if (kind === 'line' && bodyText) {
        const pts = bodyText.split(',').map((s) => s.trim().split(/\s+/).map(Number).filter(Number.isFinite))
          .filter((p) => p.length >= 3).map((p) => [p[0], p[1], p[2]]);
        if (pts.length >= 2) {
          points = pts;
          segLens = [];
          for (let i = 0; i + 1 < pts.length; i++) {
            const len = Math.hypot(pts[i + 1][0] - pts[i][0], pts[i + 1][1] - pts[i][1], pts[i + 1][2] - pts[i][2]);
            segLens.push(len);
            totalLen += len;
          }
        }
      }
      shape = {
        kind, radius: rad, rad3, areaType: +(sa.area_type || 0) || 0, width, height,
        points, segLens, totalLen, pos: parseVec3(sa.position, [0, 0, 0]),
      };
    }
    const emAngle = parseScalarCtrl(block, 'EmissionAngleController', 0).base;
    const emRange = parseScalarCtrl(block, 'EmissionOuterRangeController', 360).base;

    const layers = [];
    const reET = /<EffectType\b([^>]*)>([\s\S]*?)<\/EffectType>/gi;
    let m;
    while ((m = reET.exec(block)) !== null) {
      const ea = attrs(m[1]);
      const cls = (ea.classname || '').toLowerCase();
      const body = m[2];
      const tex = parseTextureTag(body);
      if (!tex) continue;
      const isParticle = cls.includes('particle');
      const isBeam = cls.includes('beam');
      const isBillboard = cls.includes('billboard') || cls.includes('glare');
      if (!isParticle && !isBeam && !isBillboard && !cls.includes('disk') && !cls.includes('cylinder')) continue;

      const pivNums = (ea.pivot || '').trim().split(/\s+/).map(Number).filter(Number.isFinite);
      const pivot = pivNums.length >= 2 ? [pivNums[0], pivNums[1]] : [0.5, 0.5];
      const colorCurve = parseColorCurve(body, 'Color');
      const colorTagM = /<Color\b([^>]*)>/i.exec(body);
      const colorRepeat = colorTagM ? attrs(colorTagM[1]).repeat === '1' : false;
      const baseColor = colorCurve && colorCurve.length ? [colorCurve[0].r, colorCurve[0].g, colorCurve[0].b, colorCurve[0].a] : [1, 1, 1, 1];
      const sizeCurve = parseFloatCurve(body, 'Size');
      const sizeTagM = /<Size\b([^>]*)>/i.exec(body);
      const sizeRepeat = sizeTagM ? attrs(sizeTagM[1]).repeat === '1' : false;

      layers.push({
        kind: isParticle ? 'particle' : isBeam ? 'beam' : 'billboard',
        pivot,
        gravityScale: +(ea.gravity_scale || 0) || 0,
        life: parseScalarCtrl(body, 'Life', 1400),
        rate: parseScalarCtrl(body, 'Number', 8),
        size: parseScalarCtrl(body, 'Size', isParticle ? 10 : 28),
        sizeCurve, sizeRepeat,
        speed: parseScalarCtrl(body, 'Speed', 0),
        angle: parseScalarCtrl(body, 'Angle', 0),
        spin: parseScalarCtrl(body, 'Spin', 0),
        baseColor, colorCurve, colorRepeat,
        colorOverLife: parseColorCurve(body, 'ColorOverLife'),
        sizeOverLife: parseFloatCurve(body, 'SizeOverLife'),
        tex,
      });
    }
    return { moveOffset, shape, emAngle, emRange, layers };
  }

  function indexEmittersFromFile(xmlText, defsMap) {
    if (!xmlText) return;
    const reOpen = /<([\w\-]+)\b[^>]*\bclassname="CEmitterType[^"]*"[^>]*>/gi;
    let m;
    while ((m = reOpen.exec(xmlText)) !== null) {
      const tag = m[1];
      const a = attrs(m[0]);
      const name = (a.name || '').trim().toLowerCase();
      if (!name || defsMap.has(name)) continue;
      const closeTag = '</' + tag + '>';
      const end = xmlText.indexOf(closeTag, m.index + m[0].length);
      if (end < 0) continue;
      const block = xmlText.slice(m.index, end + closeTag.length);
      defsMap.set(name, parseEmitterXmlBlock(block));
    }
  }

  async function resolveEffectDefs(packs, effectNames) {
    const cache = packs.once('sim_fx_cache', () => ({
      defs: new Map(),
      scanned: new Set(),
      files: [...packs.entries.keys()].filter((n) => n.startsWith('gfx/fx/effect/') && n.endsWith('.xml')),
    }));
    const needed = [...new Set(effectNames.map((n) => n.toLowerCase()))];
    const missing = () => needed.filter((n) => !cache.defs.has(n));
    let rem = missing();
    if (!rem.length) return cache.defs;

    // Score unscanned files so likely matches (e.g. wing_effect.xml, ego*, halloween*, etc.xml) scan first!
    const tokens = new Set();
    for (const n of rem) {
      for (const tok of n.split(/[_\-\s]+/)) {
        if (tok.length >= 3) tokens.add(tok);
      }
    }
    const unscanned = cache.files.filter((f) => !cache.scanned.has(f));
    unscanned.sort((a, b) => {
      const score = (f) => {
        let s = f.endsWith('/etc.xml') ? 2 : 0;
        for (const tok of tokens) if (f.includes(tok)) s += 5;
        return s;
      };
      return score(b) - score(a);
    });

    const BATCH = 20;
    for (let i = 0; i < unscanned.length && rem.length; i += BATCH) {
      const slice = unscanned.slice(i, i + BATCH);
      const texts = await Promise.all(slice.map((f) => packs.text(f).then((t) => [f, t || ''])));
      for (const [f, t] of texts) {
        cache.scanned.add(f);
        indexEmittersFromFile(t, cache.defs);
      }
      rem = missing();
    }
    return cache.defs;
  }

  function sampleEmitterShape(shape, out) {
    out[0] = shape.pos[0]; out[1] = shape.pos[1]; out[2] = shape.pos[2];
    if (shape.kind === 'line' && shape.points && shape.points.length >= 2) {
      const pts = shape.points;
      if (shape.totalLen > 1e-6) {
        let d = Math.random() * shape.totalLen, idx = 0;
        while (idx + 1 < shape.segLens.length && d > shape.segLens[idx]) { d -= shape.segLens[idx]; idx++; }
        const t = shape.segLens[idx] > 1e-6 ? d / shape.segLens[idx] : 0;
        const a = pts[idx], b = pts[idx + 1];
        out[0] += a[0] + (b[0] - a[0]) * t;
        out[1] += a[1] + (b[1] - a[1]) * t;
        out[2] += a[2] + (b[2] - a[2]) * t;
      } else {
        out[0] += pts[0][0]; out[1] += pts[0][1]; out[2] += pts[0][2];
      }
    } else if (shape.kind === 'circle' && shape.radius > 0) {
      const th = Math.random() * Math.PI * 2;
      const r = (shape.areaType ? Math.sqrt(Math.random()) : 1) * shape.radius;
      out[0] += Math.cos(th) * r;
      out[2] += Math.sin(th) * r;
    } else if (shape.kind === 'sphere' && (shape.rad3[0] > 0 || shape.rad3[1] > 0 || shape.rad3[2] > 0)) {
      const u = Math.random() * 2 - 1;
      const th = Math.random() * Math.PI * 2;
      const sc = shape.areaType ? Math.cbrt(Math.random()) : 1;
      const s = Math.sqrt(1 - u * u) * sc;
      out[0] += Math.cos(th) * s * shape.rad3[0];
      out[1] += u * sc * shape.rad3[1];
      out[2] += Math.sin(th) * s * shape.rad3[2];
    } else if (shape.kind === 'hemisphere' && (shape.rad3[0] > 0 || shape.rad3[1] > 0 || shape.rad3[2] > 0)) {
      const u = Math.random();
      const th = Math.random() * Math.PI * 2;
      const sc = shape.areaType ? Math.cbrt(Math.random()) : 1;
      const s = Math.sqrt(1 - u * u) * sc;
      out[0] += Math.cos(th) * s * shape.rad3[0];
      out[1] += u * sc * shape.rad3[1];
      out[2] += Math.sin(th) * s * shape.rad3[2];
    } else if (shape.kind === 'rect') {
      out[0] += (Math.random() - 0.5) * (shape.width || 10);
      out[2] += (Math.random() - 0.5) * (shape.height || 10);
    }
  }

  // ======================================================================================
  // Character Simulator Viewport (Three.js r174)
  // ======================================================================================

  class CharacterViewport {
    constructor(container, T, packs) {
      this.container = container;
      this.T = T;
      this.packs = packs;
      this.disposed = false;

      // Scene & Renderer
      this.scene = new T.Scene();
      this.bgHex = '#1e222a';
      this.scene.background = new T.Color(this.bgHex);

      this.renderer = new T.WebGLRenderer({ antialias: true, preserveDrawingBuffer: true, powerPreference: 'high-performance' });
      this.renderer.outputColorSpace = 'srgb-linear';
      this.renderer.toneMapping = 0;
      this.renderer.setPixelRatio(Math.min(2, root.devicePixelRatio || 1));
      this.container.appendChild(this.renderer.domElement);

      this.camera = new T.PerspectiveCamera(34, 1, 1, 10000);
      this.controls = new T.OrbitControls(this.camera, this.renderer.domElement);
      this.controls.enableDamping = true;
      this.controls.dampingFactor = 0.08;
      this.controls.rotateSpeed = 0.85;
      this.controls.panSpeed = 0.9;
      this.controls.zoomSpeed = 1.1;
      this.controls.enablePan = true;
      this.controls.screenSpacePanning = true;

      // Keyboard 3D navigation (WASD / Arrows / E-Space up / Q-C-Ctrl down / Shift fast / +/- / R or 0 reset)
      this.keys = new Set();
      this._onKeyDown = (e) => {
        if (e.target && /input|select|textarea/i.test(e.target.tagName)) return;
        if (e.metaKey || e.altKey) return;
        const code = e.code;
        if (code === 'ControlLeft' || code === 'ControlRight') {
          this.keys.add(code);
          return;
        }
        if (e.ctrlKey) return;
        if (/^(Key[WASDQEC]|Space|ShiftLeft|ShiftRight|Arrow\w+)$/.test(code)) {
          this.keys.add(code);
          e.preventDefault();
        } else if (e.key === '+' || e.key === '=') {
          this.zoomBy(0.82);
          e.preventDefault();
        } else if (e.key === '-' || e.key === '_') {
          this.zoomBy(1.22);
          e.preventDefault();
        } else if (code === 'KeyR' || e.key === '0' || e.key === 'Home') {
          this.setCameraPreset('front');
          e.preventDefault();
        }
      };
      this._onKeyUp = (e) => this.keys.delete(e.code);
      this._onBlur = () => this.keys.clear();
      document.addEventListener('keydown', this._onKeyDown);
      document.addEventListener('keyup', this._onKeyUp);
      root.addEventListener('blur', this._onBlur);

      this.rootGroup = null;
      this.partMeshes = []; // parallel to model.parts: { mesh, geom, posAttr, nrmAttr, posArr, nrmArr, part }
      this.textures = new Map();
      this.model = null;
      this.boneWorlds = [];
      this.fxGroup = null;
      this.fxEmitters = [];
      this.uvScrolls = [];
      this.effectsEnabled = true;

      // Animation state
      this.ani = null;       // { tracks, duration, path }
      this.aniTime = 0;      // ms
      this.aniPlaying = true;
      this.aniLoop = true;
      this.aniSpeed = 1.0;
      this.autoRotate = false;
      this.scales = { height: 1, fatness: 1, upper: 1, lower: 1 };
      this.onTimeUpdate = null;

      // Colors
      this.skinHex = '#f2d4c0';
      this.hairHex = '#4a3525';
      this.eyeHex = '#3b6ea5';
      this.eyeTexIdx = 0;
      this.mouthTexIdx = 0;

      // Resize observer
      this.ro = new ResizeObserver(() => this.resize());
      this.ro.observe(this.container);
      this.resize();

      // Render loop
      this._lastTs = performance.now();
      this._raf = 0;
      this._loop = (ts) => {
        if (this.disposed) return;
        this._raf = requestAnimationFrame(this._loop);
        const dt = Math.min(100, Math.max(0, ts - this._lastTs));
        this._lastTs = ts;

        if (this.ani && this.ani.tracks.length && this.aniPlaying) {
          const dur = this.ani.duration || 0;
          if (dur > 0) {
            this.aniTime += dt * this.aniSpeed;
            if (this.aniLoop) {
              this.aniTime = this.aniTime % dur;
            } else if (this.aniTime >= dur) {
              this.aniTime = dur;
              this.aniPlaying = false;
            }
            this.applyPose();
            if (this.onTimeUpdate) this.onTimeUpdate(this.aniTime, dur, this.aniPlaying);
          }
        }

        if (this.autoRotate && this.rootGroup) {
          this.rootGroup.rotation.y += dt * 0.00075;
        }
        if (this.keys.size) {
          this.stepKeyboardMove(dt);
        }
        this.controls.update();
        if (this.effectsEnabled && (this.fxEmitters.length || this.uvScrolls.length)) {
          this.updateEffects(dt);
        }
        this.renderer.render(this.scene, this.camera);
      };
      this._raf = requestAnimationFrame(this._loop);
    }

    resize() {
      const w = this.container.clientWidth || 640;
      const h = this.container.clientHeight || 480;
      this.renderer.setPixelRatio(Math.min(2, root.devicePixelRatio || 1));
      this.renderer.setSize(w, h, false);
      this.camera.aspect = w / h;
      this.camera.updateProjectionMatrix();
    }

    setBackground(hex) {
      const c = hexColor(hex) || '#1e222a';
      this.bgHex = c;
      this.scene.background = new this.T.Color(c);
    }

    setAutoRotate(on) {
      this.autoRotate = !!on;
      if (!on && this.rootGroup) this.rootGroup.rotation.y = 0;
    }

    setEffectsEnabled(on) {
      this.effectsEnabled = !!on;
      if (this.fxGroup) this.fxGroup.visible = this.effectsEnabled;
    }

    // Move camera & orbit target smoothly in 3D space (WASD / Arrows / E-Space up / Q-C-Ctrl down)
    stepKeyboardMove(dtMs) {
      const T = this.T, k = this.keys;
      const fwd = (k.has('KeyW') || k.has('ArrowUp') ? 1 : 0) - (k.has('KeyS') || k.has('ArrowDown') ? 1 : 0);
      const side = (k.has('KeyD') || k.has('ArrowRight') ? 1 : 0) - (k.has('KeyA') || k.has('ArrowLeft') ? 1 : 0);
      const up = (k.has('KeyE') || k.has('Space') ? 1 : 0) - (k.has('KeyQ') || k.has('KeyC') || k.has('ControlLeft') || k.has('ControlRight') ? 1 : 0);
      if (!fwd && !side && !up) return;

      const dist = Math.max(40, this.camera.position.distanceTo(this.controls.target));
      const speed = dist * 0.85 * (k.has('ShiftLeft') || k.has('ShiftRight') ? 2.8 : 1.0) * (dtMs / 1000);
      const lookDir = new T.Vector3();
      this.camera.getWorldDirection(lookDir);
      const right = new T.Vector3().crossVectors(lookDir, this.camera.up).normalize();
      const delta = new T.Vector3();
      if (fwd) delta.addScaledVector(lookDir, fwd * speed);
      if (side) delta.addScaledVector(right, side * speed);
      if (up) delta.y += up * speed;
      this.camera.position.add(delta);
      this.controls.target.add(delta);
    }

    panBy(dxFrac, dyFrac) {
      const T = this.T;
      const dist = Math.max(40, this.camera.position.distanceTo(this.controls.target));
      const step = dist * 0.5;
      const lookDir = new T.Vector3();
      this.camera.getWorldDirection(lookDir);
      const right = new T.Vector3().crossVectors(lookDir, this.camera.up).normalize();
      const camUp = new T.Vector3().crossVectors(right, lookDir).normalize();
      const delta = new T.Vector3()
        .addScaledVector(right, dxFrac * step)
        .addScaledVector(camUp, dyFrac * step);
      this.camera.position.add(delta);
      this.controls.target.add(delta);
      this.controls.update();
    }

    zoomBy(factor) {
      const offset = this.camera.position.clone().sub(this.controls.target);
      const len = offset.length();
      const next = Math.max(this.controls.minDistance || 15, Math.min(this.controls.maxDistance || 4000, len * factor));
      offset.setLength(next);
      this.camera.position.copy(this.controls.target).add(offset);
      this.controls.update();
    }

    setScales(scales) {
      this.scales = {
        height: scales.height != null ? +scales.height : 1,
        fatness: scales.fatness != null ? +scales.fatness : 1,
        upper: scales.upper != null ? +scales.upper : 1,
        lower: scales.lower != null ? +scales.lower : 1,
      };
      if (this.model) this.applyPose();
    }

    async setFaceTextures(eyeTexIdx, mouthTexIdx) {
      this.eyeTexIdx = eyeTexIdx;
      this.mouthTexIdx = mouthTexIdx;
      if (!this.model) return;
      const mats = await materials(this.packs);
      const eyePart = this.model.parts.find((p) => p.visible && p.faceRole === 'eye') || this.model.parts.find((p) => p.faceRole === 'eye');
      const mouthPart = this.model.parts.find((p) => p.visible && p.faceRole === 'mouth') || this.model.parts.find((p) => p.faceRole === 'mouth');
      const eyeMode = (eyePart && eyePart.faceUvMode) || 'atlas';
      const mouthMode = (mouthPart && mouthPart.faceUvMode) || 'atlas';
      const eyeT = await loadFaceOverlayTex(this.packs, mats, 'eye', eyeTexIdx, eyeMode);
      const mouthT = await loadFaceOverlayTex(this.packs, mats, 'mouth', mouthTexIdx, mouthMode);
      const eyeKey = '__face_eye_' + eyeMode + '_' + eyeTexIdx;
      const mouthKey = '__face_mouth_' + mouthMode + '_' + mouthTexIdx;
      this.model.textures[eyeKey] = eyeT.image;
      this.model.texinfo[eyeKey] = eyeT.info;
      this.model.textures[mouthKey] = mouthT.image;
      this.model.texinfo[mouthKey] = mouthT.info;
      this.model.eyeKey = eyeKey;
      this.model.mouthKey = mouthKey;

      for (const entry of this.partMeshes) {
        if (!entry || !entry.mesh) continue;
        if (entry.part.faceRole === 'eye') {
          const dt = this.getThreeTex(eyeKey);
          entry.mesh.material.map = dt;
          entry.mesh.material.needsUpdate = true;
        } else if (entry.part.faceRole === 'mouth') {
          const dt = this.getThreeTex(mouthKey);
          entry.mesh.material.map = dt;
          entry.mesh.material.needsUpdate = true;
        }
      }
      this.applyColors();
    }

    setColors(opts) {
      if (opts.skin) this.skinHex = hexColor(opts.skin) || this.skinHex;
      if (opts.hair) this.hairHex = hexColor(opts.hair) || this.hairHex;
      if (opts.eye) this.eyeHex = hexColor(opts.eye) || this.eyeHex;
      if (opts.slotColors && this.model) {
        for (const g of this.model.groups) {
          if (g.pocket && opts.slotColors[g.pocket]) {
            g.colors = opts.slotColors[g.pocket].slice();
          }
        }
      }
      this.applyColors();
    }

    applyColors() {
      if (!this.model) return;
      const groups = this.model.groups;
      for (const entry of this.partMeshes) {
        if (!entry || !entry.mesh) continue;
        const p = entry.part;
        const g = groups[p.group];
        let hex;
        if (p.faceRole === 'eye') {
          hex = this.eyeHex;
        } else if (p.faceRole === 'mouth') {
          hex = this.skinHex;
        } else {
          const s = slotOf(p.colormap);
          if (s === 'skin') hex = this.skinHex;
          else if (s === 'hair' || (g && g.pocket === 4 && (typeof s === 'number' && s === 1))) hex = this.hairHex;
          else if (s === 'eye') hex = this.eyeHex;
          else if (typeof s === 'number' && s > 0) {
            hex = (g && g.colors && g.colors[s - 1]) || FIXED[0];
          } else {
            const ex = extraColorSlotOf(p.colormap);
            if (ex >= 4 && g && g.extraColors && g.extraColors[ex]) hex = g.extraColors[ex];
            else if (ex === 4 && g && g.useC4Layer) hex = '#808080';
            else hex = FIXED[0];
          }
        }
        entry.mesh.material.color.setRGB(...hexRgb(hex));
      }
    }

    getThreeTex(name) {
      const T = this.T, img = this.model && this.model.textures[name];
      if (!img) return null;
      if (!this.textures.has(name)) {
        const t = new T.DataTexture(img.px, img.w, img.h);
        const info = this.model.texinfo[name], addr = (info && info.rs && info.rs.addr) || ['CLAMP', 'CLAMP'];
        const wrap = (a) => (a === 'CLAMP' ? T.ClampToEdgeWrapping : a === 'MIRROR' ? (T.MirroredRepeatWrapping || 1002) : T.RepeatWrapping);
        t.wrapS = wrap(addr[0]); t.wrapT = wrap(addr[1]);
        t.magFilter = T.LinearFilter;
        t.minFilter = T.LinearFilter;
        t.generateMipmaps = false;
        t.flipY = false;
        t.needsUpdate = true;
        this.textures.set(name, t);
      }
      return this.textures.get(name);
    }

    makeMaterial(m, texNameOverride) {
      const T = this.T;
      const texName = texNameOverride || m.texture;
      const info = this.model.texinfo[texName], rs = info && info.rs;
      const map = this.getThreeTex(texName);
      const op = rs && rs.op in OPS ? OPS[rs.op] : 0;
      const glass = !!(rs && /sphereadd/i.test(rs.rs || '') && rs.blend && rs.blend[1] === 'ONE');
      let texAlpha = !(rs && rs.vertexAlpha);
      const opaqueBlend = !(rs && rs.blend && !(rs.blend[0] === 'ONE' && rs.blend[1] === 'ZERO'));
      let shell = false;
      if (texAlpha && opaqueBlend && m.col && m.col.length) {
        let rgb = 0, a = 0;
        for (let i = 0; i < m.col.length; i += 4) { rgb = Math.max(rgb, m.col[i], m.col[i + 1], m.col[i + 2]); a = Math.max(a, m.col[i + 3]); }
        shell = rgb === 0 && a < 255;
      }
      if (shell) texAlpha = false;
      const gloss = !glass && !shell && rs && rs.op1 === 'MODULATE4X' && rs.gloss ? this.getThreeTex('gloss:' + rs.gloss) : null;
      if (gloss) { gloss.wrapS = gloss.wrapT = T.RepeatWrapping; }
      const glossMode = gloss ? (/sphere/i.test(rs.tc1) ? 1 : 2) : 0;

      const mat = new T.MeshLambertMaterial({ map, vertexColors: true, side: T.DoubleSide, alphaTest: 0.5 });
      mat.defines = { MW_OP: glass ? 6 : shell ? 7 : op };
      if (glossMode) mat.defines.MW_GLOSS = glossMode;
      mat.customProgramCacheKey = () => 'sim' + (glass ? 6 : shell ? 7 : op) + (texAlpha ? 't' : '') + glossMode;
      mat.onBeforeCompile = (s) => {
        if (gloss) s.uniforms.mwGloss = { value: gloss };
        s.fragmentShader = (gloss ? 'uniform sampler2D mwGloss;\n' : '') + s.fragmentShader;
        if (shell) {
          s.fragmentShader = s.fragmentShader.replace('#include <color_fragment>',
            '#if defined( USE_COLOR_ALPHA )\n diffuseColor.a *= max( vColor.a, 0.22 );\n#endif\nvec3 mwD = diffuseColor.rgb * 0.5;');
        } else {
          s.fragmentShader = s.fragmentShader.replace('#include <color_fragment>', [
            '#if defined( USE_COLOR_ALPHA )', ' vec3 mwV = vColor.rgb;' + (texAlpha ? '' : ' diffuseColor.a *= vColor.a;'),
            '#elif defined( USE_COLOR )', ' vec3 mwV = vColor;', '#else', ' vec3 mwV = vec3( 1.0 );', '#endif',
            'vec3 mwD = mwV * ( diffuseColor.rgb * 255.0 + 1.0 ) / 512.0;'].join('\n'));
        }
        s.fragmentShader = s.fragmentShader.replace('#include <normal_fragment_begin>',
          'float faceDirection = gl_FrontFacing ? 1.0 : - 1.0;\nvec3 normal = normalize( vNormal );\nvec3 nonPerturbedNormal = normal;');
        s.fragmentShader = s.fragmentShader
          .replace('#include <map_fragment>', '#ifdef USE_MAP\n vec4 mwTex = texture2D( map, vMapUv );\n diffuseColor.a *= mwTex.a;\n#endif')
          .replace('#include <opaque_fragment>', [
            'vec3 mwC = mwD;',
            '#ifdef USE_MAP',
            '#if MW_OP == 6', ' mwC = clamp( mwD * 0.44 + texture2D( map, normal.xy * 0.5 + 0.5 ).rgb, 0.0, 1.0 );',
            '#elif MW_OP == 7', ' mwC = clamp( mwD, 0.0, 1.0 );',
            '#elif MW_OP == 0', ' mwC = clamp( mwTex.rgb + mwD - 0.5, 0.0, 1.0 );',
            '#elif MW_OP == 1', ' mwC = clamp( 2.0 * mwTex.rgb * mwD, 0.0, 1.0 );',
            '#elif MW_OP == 2', ' mwC = mwTex.rgb * mwD;',
            '#elif MW_OP == 3', ' mwC = mwTex.rgb;',
            '#elif MW_OP == 4', ' mwC = clamp( 4.0 * mwTex.rgb * mwD, 0.0, 1.0 );',
            '#else', ' mwC = clamp( mwTex.rgb + mwD, 0.0, 1.0 );',
            '#endif', '#endif',
            '#ifdef MW_GLOSS',
            '#if MW_GLOSS == 1',
            ' vec2 mwG = vec2( 0.51 + 0.49 * normal.x, 0.51 - 0.49 * normal.y );',
            '#else',
            ' vec3 mwN = normalize( ( vec4( normal, 0.0 ) * viewMatrix ).xyz );',
            ' vec2 mwG = vec2( 0.0, 0.5 + 0.49 * dot( mwN, normalize( vec3( -0.5, -1.0, -0.559 ) ) ) );',
            '#endif',
            ' mwC = clamp( 4.0 * texture2D( mwGloss, mwG ).rgb * mwC, 0.0, 1.0 );',
            '#endif',
            'outgoingLight = mwC;',
            '#include <opaque_fragment>'].join('\n'));
      };
      applyRS(T, mat, rs);
      if (m.faceRole === 'eye' || m.faceRole === 'mouth') {
        // Draw eyes & mouth cleanly over face skin without z-fighting
        mat.polygonOffset = true;
        mat.polygonOffsetFactor = -2;
        mat.polygonOffsetUnits = -2;
        mat.depthWrite = false;
      }
      if (shell) {
        mat.transparent = true;
        mat.blending = T.NormalBlending;
        mat.alphaTest = 0;
        mat.depthWrite = false;
      }
      return mat;
    }

    // Build complete character model from config:
    // cfg = { raceRow, items: [{ pocket, row, colors }], skin, hair, eye, eyeTexIdx, mouthTexIdx,
    //         scales, allowCrossRace, hoodUp }
    async loadCharacter(cfg, keepCamera) {
      const packs = this.packs;
      const bases = byBase(packs), mats = await materials(packs);
      const row = cfg.raceRow;
      if (!row) return null;

      const out = {
        id: String(row.ID),
        raceDesc: (row.RaceDesc || '').toLowerCase(),
        framework: null,
        bones: [],
        groups: [],
        parts: [],
        textures: {},
        texinfo: {},
        bases,
        mats,
        hoodUp: !!cfg.hoodUp,
        activeWeaponSet: cfg.activeWeaponSet === 1 ? 1 : 0,
        slotUsedDyes: {}, // pocket -> Map(slot 1..3 -> Set(bone names))
      };

      const fwName = (row.Framework || '').trim().toLowerCase();
      const meshName = (row.DefaultMesh || '').trim();
      const fw0 = findRaceFile(bases.frm.get(fwName));
      const meshPath = meshName && findRaceFile(bases.pmg.get(meshName.toLowerCase()), fw0);
      out.framework = fw0 && findRaceFile(bases.frm.get(fwName), meshPath);
      const skelData = out.framework ? await packs.read(out.framework) : null;
      out.bones = parseSkeleton(skelData);
      const skel = parseFrm(skelData);
      const boneIndex = new Map(out.bones.map((b, i) => [b.key, i]));

      const addParts = async (path, group, pocket) => {
        const mesh = await convertMesh(packs, path, skel, out);
        if (!mesh) return 0;
        for (const m of mesh.meshes) {
          const bi = boneIndex.has(m.boneKey) ? boneIndex.get(m.boneKey) : -1;
          let faceRole = null;
          if (pocket === 3) {
            const tl = (m.texture || '').toLowerCase();
            const nl = (m.name || '').toLowerCase();
            if (tl === 'eye' || tl === 'ey2' || tl.includes('eye') || nl.includes('+6')) faceRole = 'eye';
            else if (tl === 'mouth' || tl.includes('mouth') || nl.includes('+7')) faceRole = 'mouth';
          }
          // Legacy G1-G13 face PMGs (e.g. 8900, 7900, 4900, 3900) map +6 (eye) into 1/16 x 1/32 of
          // eye.dds and +7 (mouth) into 1/8 x 1/16 of mouth.dds via tas_slidegrid (Pleione.dll!FUN_638ece35
          // + Renderer2.dll!FUN_100ad67f). Rescale those atlas UVs into [0..1] to sample the exact sliced
          // atlas cell (preserving native Giant mirrored brow/mouth layouts without distortion).
          // Newer C4 faces (e.g. 8916..8937) already use [0..1] UVs and sample eye_<idx>.dds / mouth_<idx>.dds.
          let faceUvMode = 'full';
          if (faceRole === 'eye' || faceRole === 'mouth') {
            let maxU = 0, maxV = 0;
            for (let i = 0; i < m.uv.length; i += 2) {
              if (m.uv[i] > maxU) maxU = m.uv[i];
              if (m.uv[i + 1] > maxV) maxV = m.uv[i + 1];
            }
            if (faceRole === 'eye' && maxU > 0 && maxU <= 0.13 && maxV > 0 && maxV <= 0.065) {
              faceUvMode = 'atlas';
              const sU = maxU <= 0.07 ? 16 : 8, sV = maxV <= 0.035 ? 32 : 16;
              for (let i = 0; i < m.uv.length; i += 2) { m.uv[i] *= sU; m.uv[i + 1] *= sV; }
            } else if (faceRole === 'mouth' && maxU > 0 && maxU <= 0.25 && maxV > 0 && maxV <= 0.13) {
              faceUvMode = 'atlas';
              const sU = maxU <= 0.135 ? 8 : 4, sV = maxV <= 0.07 ? 16 : 8;
              for (let i = 0; i < m.uv.length; i += 2) { m.uv[i] *= sU; m.uv[i + 1] *= sV; }
            }
          }
          out.parts.push({
            ...m, group, pocket, faceRole, faceUvMode, file: path,
            boneIndex: bi, parentIndex: bi >= 0 ? out.bones[bi].parent : -1, visible: true,
          });
        }
        return mesh.meshes.length;
      };

      // Group 0: Base underwear/body mesh
      out.groups.push({ kind: 'race', pocket: 0, label: 'Body', mesh: meshName, file: meshPath, colors: ['#ffffff', '#ffffff', '#ffffff'] });
      if (meshPath) await addParts(meshPath, 0, 0);

      this.skinHex = hexColor(cfg.skin) || this.skinHex;
      this.hairHex = hexColor(cfg.hair) || this.hairHex;
      this.eyeHex = hexColor(cfg.eye) || this.eyeHex;
      this.eyeTexIdx = cfg.eyeTexIdx != null ? cfg.eyeTexIdx : 0;
      this.mouthTexIdx = cfg.mouthTexIdx != null ? cfg.mouthTexIdx : 0;

      // Equipment groups
      const fields = itemFieldsFor(row.Framework || '', row.Gender, !!cfg.allowCrossRace);
      const fwLow = (row.Framework || '').toLowerCase();
      const isGiant = /giant/.test(fwLow);
      const isFemale = row.Gender === '1' || /female/.test(fwLow);
      const spreadKeys = isGiant
        ? (isFemale ? ['spread_wing_mesh_female_giant', 'spread_wing_mesh_giant', 'spread_wing_mesh_female', 'spread_wing_mesh']
          : ['spread_wing_mesh_giant', 'spread_wing_mesh_female_giant', 'spread_wing_mesh'])
        : (isFemale ? ['spread_wing_mesh_female', 'spread_wing_mesh'] : ['spread_wing_mesh', 'spread_wing_mesh_female']);
      const meshDescSpecs = [];
      const uvScrollMap = new Map();

      for (const it of cfg.items || []) {
        if (!it || !it.row) continue;
        const irow = it.row;
        let path = null, chosenMesh = '';
        // If Spread Wings is active and this item specifies a spread_wing_mesh in XML, prefer it!
        if (cfg.spreadWings !== false && irow.XML && irow.XML.includes('spread_wing_mesh')) {
          const xa = attrs(decodeEntities(irow.XML));
          for (const sk of spreadKeys) {
            const sv = (xa[sk] || '').trim();
            if (!sv) continue;
            const cands = findPmgs(bases, sv, isGiant ? (isFemale ? '/giant/female/' : '/giant/') : (isFemale ? '/female/' : '/male/'));
            if (cands.length) { path = cands[0]; chosenMesh = sv; break; }
          }
        }
        if (!path) {
          const subHint = pocketSubFolderHint(it.pocket);
          for (const f of fields) {
            let v = (irow[f] || '').trim();
            if (v.startsWith(';')) v = v.slice(1).split('<')[0];
            if (!v) continue;
            const cands = findPmgs(bases, v, folderHintForField(f), subHint);
            if (cands.length) { path = cands[0]; chosenMesh = v; break; }
          }
        }
        if (!path) continue;
        const colors = [0, 1, 2].map((i) => hexColor(it.colors && it.colors[i]) || '#ffffff');
        const gi = out.groups.length;
        out.groups.push({
          kind: 'item', id: String(irow.ID), pocket: it.pocket, mesh: chosenMesh, file: path, colors,
          anim: (/^\s*([a-z0-9_]+)/i.exec(irow.App_AnimationType || '') || [])[1] || '',
          wearType: irow.App_WearType || '', xml: irow.XML || '', attrType: irow.Attr_Type || '',
          category: irow.Category || '',
          useC4Layer: /^true$/i.test(String(irow.App_UseC4Layer || '').trim()),
          extraColors: parseExtraColors(irow.XML || ''),
        });
        await addParts(path, gi, it.pocket);

        // Check for paired <meshdesc> effect XML next to this item's .pmg!
        const xmlPath = path.slice(0, -4) + '.xml';
        if (packs.has(xmlPath)) {
          const xmlText = await packs.text(xmlPath);
          const desc = parseMeshDesc(xmlText);
          for (const fx of desc.effects) meshDescSpecs.push({ ...fx, groupIndex: gi, pocket: it.pocket });
          for (const uv of desc.uvScrolls) uvScrollMap.set(uv.name, uv);
        }
      }

      raceVisibility(out);
      linkSeams(out);

      // Load face eye/mouth overlay textures matching the active face PMG's UV mode ('atlas' vs 'full')
      const eyePart = out.parts.find((p) => p.visible && p.faceRole === 'eye') || out.parts.find((p) => p.faceRole === 'eye');
      const mouthPart = out.parts.find((p) => p.visible && p.faceRole === 'mouth') || out.parts.find((p) => p.faceRole === 'mouth');
      const eyeMode = (eyePart && eyePart.faceUvMode) || 'atlas';
      const mouthMode = (mouthPart && mouthPart.faceUvMode) || 'atlas';
      const eyeT = await loadFaceOverlayTex(packs, mats, 'eye', this.eyeTexIdx, eyeMode);
      const mouthT = await loadFaceOverlayTex(packs, mats, 'mouth', this.mouthTexIdx, mouthMode);
      const eyeKey = '__face_eye_' + eyeMode + '_' + this.eyeTexIdx;
      const mouthKey = '__face_mouth_' + mouthMode + '_' + this.mouthTexIdx;
      out.textures[eyeKey] = eyeT.image; out.texinfo[eyeKey] = eyeT.info;
      out.textures[mouthKey] = mouthT.image; out.texinfo[mouthKey] = mouthT.info;
      out.eyeKey = eyeKey;
      out.mouthKey = mouthKey;
      for (const ti of [eyeT.info, mouthT.info]) {
        const g = ti && ti.rs && ti.rs.gloss;
        if (g && !(('gloss:' + g) in out.textures)) out.textures['gloss:' + g] = await loadGloss(packs, bases, g);
      }

      // Exact Renderer2.dll!CRC_Mesh::ApplyMeshDesc matching: attach <Effect> only if the item group
      // actually has a visible attached mesh part on that parent bone and matching slot (or -1 wildcard).
      out.effects = [];
      out.uvScrolls = [...uvScrollMap.values()];
      const matchedSpecs = [];
      for (const spec of meshDescSpecs) {
        const bKey = boneKey(skel, spec.parent);
        if (!bKey) continue;
        const matchedPart = out.parts.find((p) =>
          p.visible && p.group === spec.groupIndex && p.boneKey === bKey &&
          (spec.slot === -1 || p.part === spec.slot)
        );
        if (!matchedPart) continue;
        matchedSpecs.push({
          spec,
          bIdx: boneIndex.has(bKey) ? boneIndex.get(bKey) : 0,
          partMinor: matchedPart.minor || null,
        });
      }

      if (matchedSpecs.length) {
        const fxDefs = await resolveEffectDefs(packs, matchedSpecs.map((x) => x.spec.effectName));
        for (const { spec, bIdx, partMinor } of matchedSpecs) {
          const def = fxDefs.get(spec.effectName.toLowerCase());
          if (!def || !def.layers.length) continue;
          for (const layer of def.layers) {
            const tname = layer.tex.name;
            if (tname && !(tname in out.textures)) {
              const t = await loadTexture(packs, out.bases, out.mats, tname);
              out.textures[tname] = t.image;
              out.texinfo[tname] = t.info;
            }
          }
          out.effects.push({
            boneIndex: bIdx,
            partMinor,
            offset: spec.offset,
            rotMat: spec.rotMat,
            def,
          });
        }
      }

      // Compute which dye slots (1..3) each pocket's visible parts actually use (exact MabiWiki logic)
      for (const p of out.parts) {
        if (!p.visible || !p.pocket) continue;
        const s = slotOf(p.colormap);
        const num = (p.pocket === 4 && s === 'hair') ? 1 : (typeof s === 'number' && s > 0 ? s : 0);
        if (num > 0) {
          if (!out.slotUsedDyes[p.pocket]) out.slotUsedDyes[p.pocket] = new Map();
          const m = out.slotUsedDyes[p.pocket];
          if (!m.has(num)) m.set(num, new Set());
          m.get(num).add(p.bone || p.name);
        }
      }

      // Pre-load the requested animation OFF-SCREEN before swapping the visible model into the scene,
      // so switching race/gender never flashes a mismatched skeleton or bind-pose frame!
      let nextAni = this.ani;
      let swapAni = false;
      if ('aniPath' in cfg) {
        swapAni = true;
        if (!cfg.aniPath) {
          nextAni = null;
        } else {
          const aniData = await packs.once('sim_ani:' + cfg.aniPath, () => packs.read(cfg.aniPath));
          if (aniData) {
            const parsed = parseAni(aniData);
            nextAni = { tracks: parsed.tracks, duration: parsed.duration, path: cfg.aniPath };
          } else {
            nextAni = null;
          }
        }
      }

      delete out.bases; delete out.mats;
      this.model = out;
      if (swapAni) {
        this.ani = nextAni;
        this.aniTime = 0;
        this.aniPlaying = !!(cfg.aniPlaying !== false && nextAni && nextAni.duration > 0);
      }
      this.scales = cfg.scales ? { ...cfg.scales } : this.scales;
      this.rebuildScene(!keepCamera);
      if (swapAni && this.onTimeUpdate) {
        this.onTimeUpdate(this.aniTime, this.ani ? this.ani.duration : 0, this.aniPlaying);
      }
      return out;
    }

    rebuildScene(frameCam) {
      const T = this.T;
      const prevRotY = this.rootGroup ? this.rootGroup.rotation.y : 0;
      if (this.rootGroup) {
        this.scene.remove(this.rootGroup);
        this.rootGroup.traverse((o) => {
          if (o.geometry) o.geometry.dispose();
          if (o.material) o.material.dispose();
        });
      }
      this.textures.forEach((t) => t.dispose());
      this.textures.clear();

      const rootGroup = this.rootGroup = new T.Group();
      rootGroup.scale.set(1, 1, -1); // D3D left-handed -> Three.js right-handed
      rootGroup.rotation.y = prevRotY;

      const eyeKey = this.model.eyeKey || ('__face_eye_atlas_' + this.eyeTexIdx);
      const mouthKey = this.model.mouthKey || ('__face_mouth_atlas_' + this.mouthTexIdx);

      this.partMeshes = this.model.parts.map((p) => {
        if (!p.visible || !p.tris) return null;
        const posArr = new Float32Array(p.pos);
        const nrmArr = new Float32Array(p.nrm);
        const geom = new T.BufferGeometry();
        const posAttr = new T.BufferAttribute(posArr, 3);
        const nrmAttr = new T.BufferAttribute(nrmArr, 3);
        posAttr.setUsage(T.DynamicDrawUsage);
        nrmAttr.setUsage(T.DynamicDrawUsage);
        geom.setAttribute('position', posAttr);
        geom.setAttribute('normal', nrmAttr);
        geom.setAttribute('uv', new T.BufferAttribute(p.uv, 2));
        geom.setAttribute('color', new T.BufferAttribute(p.col, 4, true));
        geom.setIndex(new T.BufferAttribute(p.idx, 1));

        const texOverride = p.faceRole === 'eye' ? eyeKey : p.faceRole === 'mouth' ? mouthKey : null;
        const mat = this.makeMaterial(p, texOverride);
        const mesh = new T.Mesh(geom, mat);
        mesh.name = p.name;
        mesh.frustumCulled = false;
        if (p.faceRole === 'eye' || p.faceRole === 'mouth') mesh.renderOrder = 2;
        rootGroup.add(mesh);
        return { mesh, geom, posAttr, nrmAttr, posArr, nrmArr, part: p };
      });

      this.scene.add(rootGroup);
      this.applyColors();
      this.applyPose();
      this.buildEffects();
      if (frameCam) this.setCameraPreset('front');
    }

    buildEffects() {
      const T = this.T;
      this.fxEmitters = [];
      this.uvScrolls = [];
      if (this.fxGroup && this.rootGroup) {
        this.rootGroup.remove(this.fxGroup);
        this.fxGroup.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      }
      this.fxGroup = new T.Group();
      this.fxGroup.visible = this.effectsEnabled;
      if (this.rootGroup) this.rootGroup.add(this.fxGroup);

      // Wire UV-scrolling textures (e.g. Sword of Elsinore fire_uv_add)
      if (this.model && this.model.uvScrolls && this.model.uvScrolls.length) {
        for (const uv of this.model.uvScrolls) {
          for (const [texKey, texObj] of this.textures) {
            if (texKey.toLowerCase() === uv.name) {
              texObj.wrapS = T.RepeatWrapping;
              texObj.wrapT = T.RepeatWrapping;
              texObj.needsUpdate = true;
              this.uvScrolls.push({ tex: texObj, uSpeed: uv.uSpeed, vSpeed: uv.vSpeed });
            }
          }
        }
      }

      if (!this.model || !this.model.effects || !this.model.effects.length) return;

      const MAX_P = 96;
      const vs = [
        'attribute vec4 aColor;',
        'varying vec2 vUv;',
        'varying vec4 vColor;',
        'void main() {',
        '  vUv = uv;',
        '  vColor = aColor;',
        '  gl_Position = projectionMatrix * modelViewMatrix * vec4(position, 1.0);',
        '}',
      ].join('\n');
      const fsAdd = [
        'uniform sampler2D uMap;',
        'varying vec2 vUv;',
        'varying vec4 vColor;',
        'void main() {',
        '  vec4 t = texture2D(uMap, vUv);',
        '  gl_FragColor = vec4(t.rgb * vColor.rgb * vColor.a, 1.0);',
        '}',
      ].join('\n');
      const fsAlpha = [
        'uniform sampler2D uMap;',
        'varying vec2 vUv;',
        'varying vec4 vColor;',
        'void main() {',
        '  vec4 t = texture2D(uMap, vUv);',
        '  gl_FragColor = vec4(t.rgb * vColor.rgb, t.a * vColor.a);',
        '}',
      ].join('\n');

      for (const eff of this.model.effects) {
        for (const layer of eff.def.layers) {
          const tex = this.getThreeTex(layer.tex.name);
          if (!tex) continue;
          const info = this.model.texinfo[layer.tex.name];
          const rsName = (info && info.rs && info.rs.rs) ? info.rs.rs.toLowerCase() : '';
          const tname = layer.tex.name;
          const isSub = rsName.includes('sub') || tname.includes('subtract');
          const isAlpha = !isSub && (rsName.includes('alphablend') || tname.includes('_alpha'));
          const isNoZ = rsName.includes('noz') || tname.includes('noz');

          const segCount = layer.kind === 'beam' && eff.def.shape.points ? Math.max(1, eff.def.shape.points.length - 1) : 1;
          const cap = layer.kind === 'particle' ? MAX_P : segCount;
          const posArr = new Float32Array(cap * 4 * 3);
          const uvArr = new Float32Array(cap * 4 * 2);
          const colArr = new Float32Array(cap * 4 * 4);
          const idxArr = new Uint16Array(cap * 6);
          for (let i = 0; i < cap; i++) {
            const v = i * 4, o = i * 6;
            idxArr[o] = v; idxArr[o + 1] = v + 1; idxArr[o + 2] = v + 2;
            idxArr[o + 3] = v; idxArr[o + 4] = v + 2; idxArr[o + 5] = v + 3;
          }
          const geom = new T.BufferGeometry();
          const posAttr = new T.BufferAttribute(posArr, 3); posAttr.setUsage(T.DynamicDrawUsage);
          const uvAttr = new T.BufferAttribute(uvArr, 2); uvAttr.setUsage(T.DynamicDrawUsage);
          const colAttr = new T.BufferAttribute(colArr, 4); colAttr.setUsage(T.DynamicDrawUsage);
          geom.setAttribute('position', posAttr);
          geom.setAttribute('uv', uvAttr);
          geom.setAttribute('aColor', colAttr);
          geom.setIndex(new T.BufferAttribute(idxArr, 1));
          geom.setDrawRange(0, 0);

          const matOpts = {
            uniforms: { uMap: { value: tex } },
            vertexShader: vs,
            fragmentShader: isAlpha ? fsAlpha : fsAdd,
            transparent: true,
            depthWrite: false,
            depthTest: !isNoZ,
            side: T.DoubleSide,
            blending: isAlpha ? T.NormalBlending : T.CustomBlending,
          };
          if (!isAlpha) {
            // Exact D3D9 rs_effect_add (ADD, ONE, ONE) & rs_effect_subtract (REVSUBTRACT, ONE, ONE)
            // with alpha channel locked (0*srcA + 1*dstA) so neither punches canvas alpha holes!
            matOpts.blendEquation = isSub ? T.ReverseSubtractEquation : T.AddEquation;
            matOpts.blendSrc = T.OneFactor;
            matOpts.blendDst = T.OneFactor;
            matOpts.blendEquationAlpha = T.AddEquation;
            matOpts.blendSrcAlpha = T.ZeroFactor;
            matOpts.blendDstAlpha = T.OneFactor;
          }
          const mat = new T.ShaderMaterial(matOpts);
          const mesh = new T.Mesh(geom, mat);
          mesh.frustumCulled = false;
          mesh.renderOrder = isSub ? 3 : isAlpha ? 4 : 5;
          this.fxGroup.add(mesh);

          this.fxEmitters.push({
            boneIndex: eff.boneIndex,
            partMinor: eff.partMinor || null,
            offset: eff.offset,
            rotMat: eff.rotMat || [1, 0, 0, 0, 1, 0, 0, 0, 1],
            def: eff.def,
            layer,
            cap,
            geom, posAttr, uvAttr, colAttr, posArr, uvArr, colArr,
            particles: [],
            spawnAcc: 0,
            bbAngle: (layer.angle.base || 0) * Math.PI / 180,
            elapsed: 0,
          });
        }
      }

      // Pre-warm particles so item sparkles & auras are visible immediately on equip
      for (let i = 0; i < 15; i++) this.updateEffects(100);
    }

    updateEffects(dtMs) {
      if (!this.rootGroup) return;
      const dtSec = Math.min(0.1, Math.max(0.001, dtMs / 1000));

      for (let i = 0; i < this.uvScrolls.length; i++) {
        const u = this.uvScrolls[i];
        u.tex.offset.x = (u.tex.offset.x + u.uSpeed * dtSec) % 1;
        u.tex.offset.y = (u.tex.offset.y + u.vSpeed * dtSec) % 1;
      }

      if (!this.fxEmitters.length) return;

      // Compute camera Right and Up axes in rootGroup local space (rootGroup has rotY and scale(1,1,-1))
      const me = this.camera.matrixWorld.elements;
      const ry = this.rootGroup.rotation.y || 0;
      const cr = Math.cos(-ry), sr = Math.sin(-ry);
      const toLocal = (wx, wy, wz) => {
        const lx = wx * cr + wz * sr;
        const lz = -wx * sr + wz * cr;
        return [lx, wy, -lz]; // flip Z for rootGroup.scale.z = -1
      };
      const camR = toLocal(me[0], me[1], me[2]);
      const camU = toLocal(me[4], me[5], me[6]);
      const camPos = toLocal(me[12], me[13], me[14]);
      const shapePt = [0, 0, 0];
      const rgba = [1, 1, 1, 1];

      for (let ei = 0; ei < this.fxEmitters.length; ei++) {
        const em = this.fxEmitters[ei];
        const boneW = (em.boneIndex >= 0 && this.boneWorlds[em.boneIndex]) || IDENTITY;
        const W = em.partMinor ? mul4(boneW, em.partMinor) : boneW;
        const R = em.rotMat;
        const ox = em.offset[0] + em.def.moveOffset[0];
        const oy = em.offset[1] + em.def.moveOffset[1];
        const oz = em.offset[2] + em.def.moveOffset[2];
        const ax = W[0] * ox + W[1] * oy + W[2] * oz + W[3];
        const ay = W[4] * ox + W[5] * oy + W[6] * oz + W[7];
        const az = W[8] * ox + W[9] * oy + W[10] * oz + W[11];

        const layer = em.layer;
        const tex = layer.tex;
        em.elapsed += dtSec;
        const tMs = em.elapsed * 1000;

        if (layer.kind === 'beam') {
          const pts = (em.def.shape.points && em.def.shape.points.length >= 2) ? em.def.shape.points : [[0, 0, 0], [0, 50, 0]];
          let sz = layer.size.base || 24;
          if (layer.sizeCurve && layer.sizeCurve.length > 1) {
            const dur = layer.sizeCurve[layer.sizeCurve.length - 1].t;
            sz = evalFloatCurve(layer.sizeCurve, layer.sizeRepeat && dur > 0 ? (tMs % dur) : tMs, sz);
          }
          const hw = Math.max(0.5, Math.abs(sz) * 0.5);
          if (layer.colorCurve && layer.colorCurve.length > 1) {
            const dur = layer.colorCurve[layer.colorCurve.length - 1].t;
            evalColorCurve(layer.colorCurve, layer.colorRepeat && dur > 0 ? (tMs % dur) : tMs, rgba);
          } else {
            rgba[0] = layer.baseColor[0]; rgba[1] = layer.baseColor[1]; rgba[2] = layer.baseColor[2]; rgba[3] = layer.baseColor[3];
          }
          let u0 = tex.u0, v0 = tex.v0, du = tex.du, dv = tex.dv;
          if (tex.mode === 'dyn' && tex.fps > 0) {
            const tot = tex.cols * tex.rows;
            const fi = Math.floor(em.elapsed * tex.fps * tot) % tot;
            u0 = tex.u0 + (fi % tex.cols) * du;
            v0 = tex.v0 + Math.floor(fi / tex.cols) * dv;
          }
          const xform = (pt) => {
            const lx = pt[0] + em.def.shape.pos[0], ly = pt[1] + em.def.shape.pos[1], lz = pt[2] + em.def.shape.pos[2];
            const rx0 = R[0] * lx + R[1] * ly + R[2] * lz, ry0 = R[3] * lx + R[4] * ly + R[5] * lz, rz0 = R[6] * lx + R[7] * ly + R[8] * lz;
            return [ax + W[0] * rx0 + W[1] * ry0 + W[2] * rz0, ay + W[4] * rx0 + W[5] * ry0 + W[6] * rz0, az + W[8] * rx0 + W[9] * ry0 + W[10] * rz0];
          };
          const pArr = em.posArr, uArr = em.uvArr, cArr = em.colArr;
          const nSeg = Math.min(em.cap, pts.length - 1);
          let prev = xform(pts[0]);
          for (let si = 0; si < nSeg; si++) {
            const next = xform(pts[si + 1]);
            const dx = next[0] - prev[0], dy = next[1] - prev[1], dz = next[2] - prev[2];
            const vx = camPos[0] - 0.5 * (prev[0] + next[0]), vy = camPos[1] - 0.5 * (prev[1] + next[1]), vz = camPos[2] - 0.5 * (prev[2] + next[2]);
            let sx = dy * vz - dz * vy, sy = dz * vx - dx * vz, sz2 = dx * vy - dy * vx;
            const sl = Math.hypot(sx, sy, sz2);
            if (sl > 1e-4) { const inv = hw / sl; sx *= inv; sy *= inv; sz2 *= inv; }
            else { sx = camR[0] * hw; sy = camR[1] * hw; sz2 = camR[2] * hw; }
            const vp = si * 12;
            pArr[vp]     = prev[0] - sx; pArr[vp + 1]  = prev[1] - sy; pArr[vp + 2]  = prev[2] - sz2;
            pArr[vp + 3] = next[0] - sx; pArr[vp + 4]  = next[1] - sy; pArr[vp + 5]  = next[2] - sz2;
            pArr[vp + 6] = next[0] + sx; pArr[vp + 7]  = next[1] + sy; pArr[vp + 8]  = next[2] + sz2;
            pArr[vp + 9] = prev[0] + sx; pArr[vp + 10] = prev[1] + sy; pArr[vp + 11] = prev[2] + sz2;
            const vu = si * 8;
            uArr[vu] = u0; uArr[vu + 1] = v0 + dv; uArr[vu + 2] = u0 + du; uArr[vu + 3] = v0 + dv;
            uArr[vu + 4] = u0 + du; uArr[vu + 5] = v0; uArr[vu + 6] = u0; uArr[vu + 7] = v0;
            const vc = si * 16;
            for (let k = 0; k < 4; k++) {
              cArr[vc + k * 4] = rgba[0]; cArr[vc + k * 4 + 1] = rgba[1]; cArr[vc + k * 4 + 2] = rgba[2]; cArr[vc + k * 4 + 3] = rgba[3];
            }
            prev = next;
          }
          em.geom.setDrawRange(0, nSeg * 6);
          em.posAttr.needsUpdate = true;
          em.uvAttr.needsUpdate = true;
          em.colAttr.needsUpdate = true;
          continue;
        }

        if (layer.kind === 'billboard') {
          em.bbAngle += (layer.spin.base || 0) * 0.45 * dtSec;
          let sz = layer.size.base || 24;
          if (layer.sizeCurve && layer.sizeCurve.length > 1) {
            const dur = layer.sizeCurve[layer.sizeCurve.length - 1].t;
            sz = evalFloatCurve(layer.sizeCurve, layer.sizeRepeat && dur > 0 ? (tMs % dur) : tMs, sz);
          }
          const hs = Math.max(1, Math.abs(sz) * 0.5);
          const ca = Math.cos(em.bbAngle), sa = Math.sin(em.bbAngle);
          const rx = (camR[0] * ca + camU[0] * sa) * hs;
          const ry2 = (camR[1] * ca + camU[1] * sa) * hs;
          const rz = (camR[2] * ca + camU[2] * sa) * hs;
          const ux = (-camR[0] * sa + camU[0] * ca) * hs;
          const uy = (-camR[1] * sa + camU[1] * ca) * hs;
          const uz = (-camR[2] * sa + camU[2] * ca) * hs;

          const p = em.posArr, u = em.uvArr, c = em.colArr;
          p[0] = ax - rx - ux; p[1] = ay - ry2 - uy; p[2] = az - rz - uz;
          p[3] = ax + rx - ux; p[4] = ay + ry2 - uy; p[5] = az + rz - uz;
          p[6] = ax + rx + ux; p[7] = ay + ry2 + uy; p[8] = az + rz + uz;
          p[9] = ax - rx + ux; p[10] = ay - ry2 + uy; p[11] = az - rz + uz;

          let u0 = tex.u0, v0 = tex.v0, du = tex.du, dv = tex.dv;
          if (tex.mode === 'dyn' && tex.fps > 0) {
            const tot = tex.cols * tex.rows;
            const fi = Math.floor(em.elapsed * tex.fps * tot) % tot;
            u0 = tex.u0 + (fi % tex.cols) * du;
            v0 = tex.v0 + Math.floor(fi / tex.cols) * dv;
          }
          u[0] = u0; u[1] = v0 + dv; u[2] = u0 + du; u[3] = v0 + dv;
          u[4] = u0 + du; u[5] = v0; u[6] = u0; u[7] = v0;

          if (layer.colorCurve && layer.colorCurve.length > 1) {
            const dur = layer.colorCurve[layer.colorCurve.length - 1].t;
            evalColorCurve(layer.colorCurve, layer.colorRepeat && dur > 0 ? (tMs % dur) : tMs, rgba);
          } else {
            rgba[0] = layer.baseColor[0]; rgba[1] = layer.baseColor[1]; rgba[2] = layer.baseColor[2]; rgba[3] = layer.baseColor[3];
          }
          for (let k = 0; k < 4; k++) {
            c[k * 4] = rgba[0]; c[k * 4 + 1] = rgba[1]; c[k * 4 + 2] = rgba[2]; c[k * 4 + 3] = rgba[3];
          }
          em.geom.setDrawRange(0, 6);
          em.posAttr.needsUpdate = true;
          em.uvAttr.needsUpdate = true;
          em.colAttr.needsUpdate = true;
          continue;
        }

        // Particle emitter
        const rate = Math.max(0.5, Math.min(60, Math.abs(layer.rate.base || 6)));
        em.spawnAcc += rate * dtSec;
        while (em.spawnAcc >= 1 && em.particles.length < em.cap) {
          em.spawnAcc -= 1;
          sampleEmitterShape(em.def.shape, shapePt);
          const rx0 = R[0] * shapePt[0] + R[1] * shapePt[1] + R[2] * shapePt[2];
          const ry0 = R[3] * shapePt[0] + R[4] * shapePt[1] + R[5] * shapePt[2];
          const rz0 = R[6] * shapePt[0] + R[7] * shapePt[1] + R[8] * shapePt[2];
          const sx = W[0] * rx0 + W[1] * ry0 + W[2] * rz0;
          const sy = W[4] * rx0 + W[5] * ry0 + W[6] * rz0;
          const sz = W[8] * rx0 + W[9] * ry0 + W[10] * rz0;

          const lifeSec = Math.max(0.15, Math.min(6, Math.abs(sampleCtrl(layer.life) || 1200) / 1000));
          const spd = Math.abs(sampleCtrl(layer.speed) || 0);
          const phi = Math.random() * Math.PI * 2;
          const elev = (Math.random() - 0.5) * Math.PI * Math.min(1, Math.max(0.15, (em.def.emRange || 180) / 180));
          const vx = Math.cos(phi) * Math.cos(elev) * spd;
          const vy = Math.sin(elev) * spd;
          const vz = Math.sin(phi) * Math.cos(elev) * spd;

          em.particles.push({
            x: ax + sx, y: ay + sy, z: az + sz,
            vx, vy, vz,
            age: 0,
            life: lifeSec,
            size: Math.max(1, Math.abs(sampleCtrl(layer.size) || 8)),
            angle: (sampleCtrl(layer.angle) || 0) * Math.PI / 180,
            spin: (sampleCtrl(layer.spin) || 0) * 0.5,
            frame0: tex.randomFrame ? Math.floor(Math.random() * (tex.cols * tex.rows)) : 0,
          });
        }
        if (em.spawnAcc > 4) em.spawnAcc = 0;

        const grav = (layer.gravityScale || 0) * -28;
        const px = layer.pivot ? layer.pivot[0] : 0.5, py = layer.pivot ? layer.pivot[1] : 0.5;
        const asp = tex.aspect || 1;
        const pArr = em.posArr, uArr = em.uvArr, cArr = em.colArr;
        let active = 0;
        for (let pi = em.particles.length - 1; pi >= 0; pi--) {
          const pt = em.particles[pi];
          pt.age += dtSec;
          if (pt.age >= pt.life) {
            em.particles.splice(pi, 1);
            continue;
          }
          pt.vy += grav * dtSec;
          pt.x += pt.vx * dtSec;
          pt.y += pt.vy * dtSec;
          pt.z += pt.vz * dtSec;
          pt.angle += pt.spin * dtSec;

          const tNorm = pt.age / pt.life;
          const szScale = evalFloatCurve(layer.sizeOverLife, tNorm, 1);
          const wSz = Math.max(0.8, pt.size * Math.max(0.05, szScale));
          const hSz = wSz * asp;

          if (layer.colorOverLife) {
            evalColorCurve(layer.colorOverLife, tNorm, rgba);
            rgba[0] *= layer.baseColor[0];
            rgba[1] *= layer.baseColor[1];
            rgba[2] *= layer.baseColor[2];
            rgba[3] *= layer.baseColor[3];
          } else {
            // Smooth fade-in and fade-out when no explicit ColorOverLife curve is given
            const fade = tNorm < 0.15 ? (tNorm / 0.15) : (tNorm > 0.75 ? ((1 - tNorm) / 0.25) : 1);
            rgba[0] = layer.baseColor[0];
            rgba[1] = layer.baseColor[1];
            rgba[2] = layer.baseColor[2];
            rgba[3] = layer.baseColor[3] * fade;
          }

          const ca = Math.cos(pt.angle), sa = Math.sin(pt.angle);
          const rx = camR[0] * ca + camU[0] * sa;
          const ry2 = camR[1] * ca + camU[1] * sa;
          const rz = camR[2] * ca + camU[2] * sa;
          const ux = -camR[0] * sa + camU[0] * ca;
          const uy = -camR[1] * sa + camU[1] * ca;
          const uz = -camR[2] * sa + camU[2] * ca;
          const x0 = -px * wSz, x1 = (1 - px) * wSz, y0 = -py * hSz, y1 = (1 - py) * hSz;

          const vp = active * 12;
          pArr[vp]     = pt.x + rx * x0 + ux * y0; pArr[vp + 1]  = pt.y + ry2 * x0 + uy * y0; pArr[vp + 2]  = pt.z + rz * x0 + uz * y0;
          pArr[vp + 3] = pt.x + rx * x1 + ux * y0; pArr[vp + 4]  = pt.y + ry2 * x1 + uy * y0; pArr[vp + 5]  = pt.z + rz * x1 + uz * y0;
          pArr[vp + 6] = pt.x + rx * x1 + ux * y1; pArr[vp + 7]  = pt.y + ry2 * x1 + uy * y1; pArr[vp + 8]  = pt.z + rz * x1 + uz * y1;
          pArr[vp + 9] = pt.x + rx * x0 + ux * y1; pArr[vp + 10] = pt.y + ry2 * x0 + uy * y1; pArr[vp + 11] = pt.z + rz * x0 + uz * y1;

          let u0 = tex.u0, v0 = tex.v0, du = tex.du, dv = tex.dv;
          if (tex.mode === 'dyn') {
            const tot = tex.cols * tex.rows;
            const fi = tex.fps > 0
              ? (pt.frame0 + Math.floor(pt.age * tex.fps * tot)) % tot
              : (pt.frame0 % tot);
            u0 = tex.u0 + (fi % tex.cols) * du;
            v0 = tex.v0 + Math.floor(fi / tex.cols) * dv;
          }
          const vu = active * 8;
          uArr[vu] = u0; uArr[vu + 1] = v0 + dv;
          uArr[vu + 2] = u0 + du; uArr[vu + 3] = v0 + dv;
          uArr[vu + 4] = u0 + du; uArr[vu + 5] = v0;
          uArr[vu + 6] = u0; uArr[vu + 7] = v0;

          const vc = active * 16;
          for (let k = 0; k < 4; k++) {
            cArr[vc + k * 4] = rgba[0];
            cArr[vc + k * 4 + 1] = rgba[1];
            cArr[vc + k * 4 + 2] = rgba[2];
            cArr[vc + k * 4 + 3] = rgba[3];
          }
          active++;
        }

        em.geom.setDrawRange(0, active * 6);
        em.posAttr.needsUpdate = true;
        em.uvAttr.needsUpdate = true;
        em.colAttr.needsUpdate = true;
      }
    }

    async setAnimation(aniPath, play = true) {
      if (!aniPath) {
        this.ani = null;
        this.aniTime = 0;
        this.aniPlaying = false;
        this.applyPose();
        if (this.onTimeUpdate) this.onTimeUpdate(0, 0, false);
        return { duration: 0, ok: true };
      }
      const data = await this.packs.once('sim_ani:' + aniPath, () => this.packs.read(aniPath));
      if (!data) return { duration: 0, ok: false };
      const parsed = parseAni(data);
      this.ani = { tracks: parsed.tracks, duration: parsed.duration, path: aniPath };
      this.aniTime = 0;
      this.aniPlaying = !!play && parsed.duration > 0;
      this.applyPose();
      if (this.onTimeUpdate) this.onTimeUpdate(0, parsed.duration, this.aniPlaying);
      return { duration: parsed.duration, ok: parsed.tracks.length > 0 };
    }

    setAniTime(ms) {
      if (!this.ani) return;
      this.aniTime = Math.max(0, Math.min(this.ani.duration || 0, ms));
      this.applyPose();
      if (this.onTimeUpdate) this.onTimeUpdate(this.aniTime, this.ani.duration || 0, this.aniPlaying);
    }

    setAniPlaying(play) {
      this.aniPlaying = !!play;
      if (this.aniPlaying && this.ani && this.ani.duration > 0 && this.aniTime >= this.ani.duration) {
        this.aniTime = 0;
      }
      if (this.onTimeUpdate) this.onTimeUpdate(this.aniTime, this.ani ? this.ani.duration : 0, this.aniPlaying);
    }

    // Fast in-place skinning + seam welding at 60 FPS with zero allocations per frame
    applyPose() {
      if (!this.model || !this.partMeshes.length) return;
      const tracks = this.ani ? this.ani.tracks : null;
      this.boneWorlds = new Array(this.model.bones.length);
      const mats = poseMatricesAt(this.model.bones, tracks, this.aniTime, this.scales, this.boneWorlds);

      for (let pi = 0; pi < this.partMeshes.length; pi++) {
        const entry = this.partMeshes[pi];
        if (!entry) continue;
        const p = entry.part;
        const X = (p.boneIndex >= 0 && mats[p.boneIndex]) || IDENTITY;
        const srcP = p.pos, srcN = p.nrm, dstP = entry.posArr, dstN = entry.nrmArr;
        const n = p.verts;
        const m0 = X[0], m1 = X[1], m2 = X[2], m3 = X[3];
        const m4 = X[4], m5 = X[5], m6 = X[6], m7 = X[7];
        const m8 = X[8], m9 = X[9], m10 = X[10], m11 = X[11];

        for (let i = 0, o = 0; i < n; i++, o += 3) {
          const x = srcP[o], y = srcP[o + 1], z = srcP[o + 2];
          dstP[o]     = m0 * x + m1 * y + m2 * z + m3;
          dstP[o + 1] = m4 * x + m5 * y + m6 * z + m7;
          dstP[o + 2] = m8 * x + m9 * y + m10 * z + m11;

          const nx = srcN[o], ny = srcN[o + 1], nz = srcN[o + 2];
          const qx = m0 * nx + m1 * ny + m2 * nz;
          const qy = m4 * nx + m5 * ny + m6 * nz;
          const qz = m8 * nx + m9 * ny + m10 * nz;
          const invL = 1 / Math.max(1e-6, Math.hypot(qx, qy, qz));
          dstN[o]     = qx * invL;
          dstN[o + 1] = qy * invL;
          dstN[o + 2] = qz * invL;
        }
      }

      // Seam welding across parts
      const welds = this.model.welds || [];
      for (let wi = 0; wi < welds.length; wi++) {
        const set = welds[wi];
        let sw = 0;
        for (let k = 0; k < set.length; k++) {
          if (this.partMeshes[set[k][0]]) sw += set[k][2] > 0 ? set[k][2] : 0;
        }
        const even = sw <= 0;
        let px = 0, py = 0, pz = 0, nx = 0, ny = 0, nz = 0, total = 0;
        for (let k = 0; k < set.length; k++) {
          const [pi, vi, w0, smooth] = set[k];
          const entry = this.partMeshes[pi];
          if (!entry) continue;
          const w = even ? 1 : Math.max(0, w0);
          total += w;
          const o = vi * 3;
          px += w * entry.posArr[o]; py += w * entry.posArr[o + 1]; pz += w * entry.posArr[o + 2];
          if (smooth) {
            nx += w * entry.nrmArr[o]; ny += w * entry.nrmArr[o + 1]; nz += w * entry.nrmArr[o + 2];
          }
        }
        if (!total) continue;
        const invT = 1 / total;
        px *= invT; py *= invT; pz *= invT;
        const nLen = Math.hypot(nx, ny, nz);
        const invN = nLen > 1e-6 ? 1 / nLen : 0;
        nx *= invN; ny *= invN; nz *= invN;

        for (let k = 0; k < set.length; k++) {
          const [pi, vi, , smooth] = set[k];
          const entry = this.partMeshes[pi];
          if (!entry) continue;
          const o = vi * 3;
          entry.posArr[o] = px; entry.posArr[o + 1] = py; entry.posArr[o + 2] = pz;
          if (smooth && invN) {
            entry.nrmArr[o] = nx; entry.nrmArr[o + 1] = ny; entry.nrmArr[o + 2] = nz;
          }
        }
      }

      for (let pi = 0; pi < this.partMeshes.length; pi++) {
        const entry = this.partMeshes[pi];
        if (!entry) continue;
        entry.posAttr.needsUpdate = true;
        entry.nrmAttr.needsUpdate = true;
      }
    }

    setCameraPreset(preset) {
      const T = this.T;
      if (!this.rootGroup) return;
      const prevFxVis = this.fxGroup ? this.fxGroup.visible : false;
      if (this.fxGroup) this.fxGroup.visible = false;
      this.rootGroup.updateMatrixWorld(true);
      const box = new T.Box3().setFromObject(this.rootGroup);
      if (this.fxGroup) this.fxGroup.visible = prevFxVis;
      if (box.isEmpty()) return;
      const size = box.getSize(new T.Vector3());
      const center = box.getCenter(new T.Vector3());
      const r = Math.max(size.x, size.y, size.z) || 160;
      const cam = this.camera;
      cam.near = Math.max(0.5, r / 200);
      cam.far = r * 120;
      cam.updateProjectionMatrix();
      this.controls.minDistance = r * 0.12;
      this.controls.maxDistance = r * 8;

      if (preset === 'face') {
        const targetY = box.max.y - size.y * 0.14;
        const d = size.y * 0.42;
        this.controls.target.set(center.x, targetY, center.z);
        cam.position.set(center.x + d * 0.18, targetY + d * 0.05, center.z + d);
      } else if (preset === 'back') {
        const d = r / Math.tan(cam.fov * Math.PI / 360) * 0.72;
        this.controls.target.copy(center);
        cam.position.set(center.x - d * 0.35, center.y + d * 0.12, center.z - d * 0.92);
      } else {
        // Front 3/4 view (like maples.im)
        const d = r / Math.tan(cam.fov * Math.PI / 360) * 0.72;
        const yaw = (preset === 'straight' ? 0 : 22) * Math.PI / 180;
        const pitch = 8 * Math.PI / 180;
        this.controls.target.copy(center);
        cam.position.set(
          center.x + d * Math.sin(yaw) * Math.cos(pitch),
          center.y + d * Math.sin(pitch),
          center.z + d * Math.cos(yaw) * Math.cos(pitch)
        );
      }
      this.controls.update();
    }

    takeScreenshot() {
      this.renderer.render(this.scene, this.camera);
      return this.renderer.domElement.toDataURL('image/png');
    }

    dispose() {
      this.disposed = true;
      cancelAnimationFrame(this._raf);
      this.ro.disconnect();
      document.removeEventListener('keydown', this._onKeyDown);
      document.removeEventListener('keyup', this._onKeyUp);
      root.removeEventListener('blur', this._onBlur);
      this.controls.dispose();
      if (this.rootGroup) {
        this.rootGroup.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      }
      this.textures.forEach((t) => t.dispose());
      this.renderer.dispose();
    }
  }

  root.MabiCharSim3D = {
    CharacterViewport,
    colorMaps,
    dyeOf,
    sysPalette,
    byBase,
    materials,
    parseAni,
    slotOf,
    hexColor,
    hexRgb,
    decodeEntities,
    attrs,
  };
})(typeof window !== 'undefined' ? window : globalThis);
