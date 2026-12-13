/* Mabinogi Wiki: 3D item, monster and prop viewer.
 *
 *   MabiWikiViewer.open(containerElement, itemId, options) -> { close(), setDyes([hex, hex, hex]) }
 *   MabiWikiViewer.openRace(containerElement, raceId, options) -> { close(), setDyes([hex, hex, hex]) }
 *   MabiWikiViewer.openProp(containerElement, classIds, options) -> { close() }
 *
 * openProp shows a prop (db/propdb.xml class: tree, rock, herb patch, building) as region3d.js's
 * walker draws it: the first of the class ids with a model.
 *
 * openRace shows a db/race.xml race (monster, NPC, pet): DefaultMesh on its Framework skeleton,
 * plus what FirstCreateStript's additemex puts on it, in the bind pose or the first frame of its
 * Standing / Battle stance animation (db/motion.xml). Its options: row (the race's race.xml
 * attributes; else looked up like items' rows), colors (['#rrggbb' x3]: the body's colors, which
 * the client doesn't have for monsters), skin, pose ('bind', 'StandFriendly01', 'StandOffensive01'),
 * yaw, pitch, zoom, spin.
 *
 * The models come straight from the player's own game packs (package\*.pack), read in the
 * browser: nothing is converted ahead of time and the game needn't run. Chrome lets a page opened
 * from file:// read a folder the user picks (showDirectoryPicker); the folder's handle is kept in
 * IndexedDB, so later visits need at most one click to allow it again. Browsers without the picker
 * get <input type=file webkitdirectory> on the package folder instead, every visit.
 *
 * A classic script (Chrome runs no module scripts from file://). three.js is loaded on demand from
 * (window.MABIWIKI_BASE || '') + 'lib/three-bundle.min.js'. The formats are described where each
 * is read below. Effects (particles, glows, beams) aren't shown.
 *
 * options (all optional):
 *   row     the item's itemdb attributes ({ File_FieldMesh: ..., App_Color1: ... }); otherwise the
 *           row is looked up in window.GAME_DATA's db/itemdb.xml, else in the packs.
 *   variant index of the model to show first (0 = first: dropped, then worn)
 *   stat    pose ('r', 'lr', 'e', 'le' ...); dyes: ['#rrggbb', ...] for dye 1-3
 *   yaw, pitch (degrees), zoom (1 = fit), spin (bool)
 *
 * A hosted copy of the wiki (MabiWiki_Hostable, set up with 3D models) sets window.MABIWIKI_MODELS to its models folder: the
 * model files its pages use, written by exportModels from the packs, read over HTTP (HostedPacks).
 *
 * MabiWikiViewer.usePackFiles(files) gives the packs as File objects (tests, other pages);
 * usePacks(packs) packs already open (MabiPacks.open).
 * MabiWikiViewer.core: the pack reader and converter without any page (used by the Node test).
 * For region3d.js's walker, core also has makeCreature(T, packs, spec): an NPC or monster dressed
 * as the game dresses it and playing its idle, skinned on the GPU, many at once (see "Creatures"
 * near the end); and the props' .set animations: propModel gives each model's bones and animation,
 * boneDeltas poses them (see "Prop animations").
 * The pack reader itself is packs.js (MabiPacks), loaded from next to this file when the page
 * doesn't have it yet.
 */
(function (root) {
  'use strict';

  const BASE = () => root.MABIWIKI_BASE || '';
  const enc = new TextDecoder('latin1');

  // ======================================================================================
  // Packs: packs.js (MabiPacks), the reader the wiki's preparer uses too
  // ======================================================================================
  // The page usually has it already (the single-file page carries it); otherwise it's loaded from
  // next to this file (lib/packs.js), or required in Node. The viewer waits for it before it opens
  // packs (packsLib); what it calls later (decodeDds, asText) is there by then.
  const here = typeof document !== 'undefined' && document.currentScript && /^(file|https?):/.test(document.currentScript.src) ? document.currentScript.src : '';
  if (!root.MabiPacks && typeof require === 'function') { try { require('./packs.js'); } catch (e) { /* not Node's require */ } }
  let libPromise = null;
  function packsLib() {
    if (root.MabiPacks) return Promise.resolve(root.MabiPacks);
    if (!libPromise) {
      libPromise = new Promise((resolve, reject) => {
        const s = document.createElement('script');
        s.src = here ? here.replace(/[^/]*$/, 'packs.js') : BASE() + 'lib/packs.js';
        s.onload = () => (root.MabiPacks ? resolve(root.MabiPacks) : reject(new Error('packs.js')));
        s.onerror = () => { libPromise = null; reject(new Error('packs.js')); };
        document.head.appendChild(s);
      });
    }
    return libPromise;
  }
  if (!root.MabiPacks && typeof document !== 'undefined') packsLib().catch(() => {});
  const P = () => root.MabiPacks;
  const mtLowBytes = (seed, n) => P().mtLowBytes(seed, n);
  const decodeDds = (d) => P().decodeDds(d);
  const asText = (d) => P().asText(d);

  // The two kinds of packs the viewer adds, made once packs.js is there.
  let classes = null;
  function packClasses() {
    if (classes) return classes;
    const { Packs } = P();

    // A hosted copy of the wiki (MabiWiki_Hostable with 3D): the model files its pages use, each stored as the
    // pack has it once un-XORed (zlib or not), under MABIWIKI_MODELS, whose index.json lists them
    // ({ files: [[name, path, seed, size, compressed]], motions: motionIndex's list }). Read over
    // HTTP, so not from file://.
    class HostedPacks extends Packs {
      static async open(base) {
        const r = await fetch(base + 'index.json');
        if (!r.ok) throw new Error('index.json: ' + r.status);
        const index = await r.json();
        const packs = new HostedPacks();
        packs.base = base;
        packs.motions = index.motions || [];
        for (const [name, path, seed, size, compressed] of index.files || []) packs.entries.set(name, { name, path, seed, size, compressed });
        return packs;
      }

      async raw(name) {
        const e = this.entries.get(name);
        if (!e) return null;
        const url = this.base + e.path.split('/').map(encodeURIComponent).join('/');
        // A dropped connection is tried again (twice); an HTTP error isn't.
        for (let tries = 0; ; tries++) {
          let r;
          try { r = await fetch(url); } catch (err) { if (tries < 2) continue; throw err; }
          if (!r.ok) throw new Error(name + ': ' + r.status);
          return { data: new Uint8Array(await r.arrayBuffer()), compressed: !!e.compressed };
        }
      }
    }

    // The packs as the converters read them, noting each file read (for a hosted copy's models). Textures aren't
    // decoded (noDecode): only which files they are matters.
    class RecordingPacks extends Packs {
      constructor(inner) {
        super();
        this.inner = inner;
        this.entries = inner.entries;
        this.seen = new Set();
        this.noDecode = true;
      }

      raw(name) {
        if (this.entries.has(name)) this.seen.add(name);
        return this.inner.raw(name);
      }
    }
    classes = { HostedPacks, RecordingPacks };
    return classes;
  }
  const isHosted = (packs) => !!classes && packs instanceof classes.HostedPacks;

  // ======================================================================================
  // .pmg meshes, .frm skeletons, .dds textures
  // ======================================================================================

  function cstr(u8, at, n) {
    let end = at;
    const stop = Math.min(at + n, u8.length);
    while (end < stop && u8[end] !== 0) end++;
    return enc.decode(u8.subarray(at, end));
  }

  // The parts of a mesh file; stops at the first chunk it can't read.
  function parsePmg(d) {
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const parts = [];
    if (d.length < 0x8e || cstr(d, 0, 4) !== 'pmg') return { parts, problem: 'not a pmg' };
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
          // alpha: the u32 after the part number is 1 on parts drawn see-through by their vertex alpha
          // (alpha doors, glass, water, light shafts: 705 of 12,661 scene parts, every one with vertex
          // alpha below 255 somewhere; the opaque parts carry 255 throughout).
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
        // The tag before the box is 64; a few files (tool_c4_tinyharp_01) have 0 there, same layout.
        const tag = dv.getInt32(p, true);
        if (tag !== 64 && tag !== 0) { problem = 'no 64 tag'; break; }
      } catch (e) { problem = 'short chunk'; break; }
      p += 4 + 60; // the tag, then the box
      const [faceCount, vertexCount] = [counts[10], counts[14]];
      const [faceBytes, stripBytes, vertexBytes, skinBytes] = counts.slice(25, 29);
      if ([faceCount, vertexCount, faceBytes, stripBytes, vertexBytes, skinBytes].some((x) => x < 0) || faceCount * 2 > faceBytes ||
          vertexCount * 36 > vertexBytes || p + faceBytes + stripBytes + vertexBytes > d.length) { problem = 'bad counts'; break; }
      m.faces = new Uint16Array(faceCount - (faceCount % 3));
      for (let i = 0; i < m.faces.length; i++) m.faces[i] = dv.getUint16(p + 2 * i, true);
      p += faceBytes + stripBytes;
      m.vertexCount = vertexCount;
      m.vertexAt = p;
      // Skin entries (16 bytes: i32 vertex, i32 0, f32 weight, i32 flag) follow the vertices.
      m.skinCount = counts[15] > 0 && counts[15] * 16 <= skinBytes && p + vertexBytes + skinBytes <= d.length ? counts[15] : 0;
      m.skinAt = p + vertexBytes;
      parts.push(m);
      if (!chunkSize) break;
      pos = S + chunkSize;
    }
    groupParts(d, dv, parts);
    return { parts, problem, dv };
  }

  // The header's subgroup table, as the client reads it (CMeshGroup::Read): after "pmg\0", a u16
  // version and the u32 header size come char[128] group and u32 subgroup count, then per subgroup
  // char[32] key1 (the state: f1, x1, h3, fistl, r, e, cover...), char[32] key2 (the size: s, m, l,
  // or none) and u32 count, then count entries of u32 chunk size, char[32] name, char[128] full
  // name, char[32] joint, u32 slot, u32 0, in the chunks' order. Each part gets key1, key2, sub (its
  // subgroup's index) and linked: the game links a part only when its entry's name is its joint
  // (helper boxes, footsteps and head01-style copies aren't). When the table doesn't line up with
  // the chunks read (a few files), each part keeps its own state, no size, and is linked.
  function groupParts(d, dv, parts) {
    const entries = [];
    try {
      const end = dv.getUint32(6, true), subs = dv.getUint32(138, true);
      let p = 142;
      for (let s = 0; s < subs && s < 4096 && p + 68 <= end; s++) {
        const key1 = cstr(d, p, 32).toLowerCase(), key2 = cstr(d, p + 32, 32).toLowerCase(), count = dv.getUint32(p + 64, true);
        p += 68;
        for (let k = 0; k < count && p + 204 <= end; k++, p += 204) {
          entries.push({ key1, key2, sub: s, name: cstr(d, p + 4, 32), joint: cstr(d, p + 164, 32) });
        }
      }
    } catch (e) { entries.length = 0; }
    const lined = entries.length === parts.length && entries.every((e, i) => e.name.toLowerCase() === parts[i].bone.toLowerCase());
    parts.forEach((m, i) => {
      const e = lined ? entries[i] : null;
      m.key1 = e ? e.key1 : (m.stat || '').toLowerCase();
      m.key2 = e ? e.key2 : '';
      m.sub = e ? e.sub : -1;
      m.linked = e ? e.name === e.joint : true;
    });
  }

  // {bone name without its _/- prefix, lower case: bone->model matrix (#2, row-major)}.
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

  // The info line's note of parts left out for want of their bone.
  const hiddenNote = (n) => (n ? ', ' + n + ' left out (no bone to place ' + (n === 1 ? 'it' : 'them') + ' on)' : '');

  // A part's bone name as the skeletons key it.
  const boneName = (name) => name.replace(/^[\s_-]+/, '').trim().toLowerCase();

  // The skeleton's bone for a part (bones: a Map or Set by key): its own, else the same name but for
  // a number or _suffix (head01 -> head, arm2l01 -> arm2l, leg2l_s -> leg2l, chest -> chest1); null
  // when the skeleton has none: helper objects (footsteps, box01) and bones another skeleton has.
  function boneKey(bones, name) {
    const k = boneName(name);
    if (bones.has(k)) return k;
    const m = /^(.*[a-z])(\d+|_[a-z]+)$/.exec(k);
    if (m && bones.has(m[1])) return m[1];
    return bones.has(k + '1') ? k + '1' : null;
  }

  function mul4(a, b) {
    const o = new Float64Array(16);
    for (let r = 0; r < 4; r++) for (let c = 0; c < 4; c++) {
      let s = 0;
      for (let k = 0; k < 4; k++) s += a[r * 4 + k] * b[k * 4 + c];
      o[r * 4 + c] = s;
    }
    return o;
  }
  const IDENTITY = new Float64Array([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]);

  // DDS textures: packs.js decodeDds, as Kanan decodes them.

  // ======================================================================================
  // Materials (material/_define): texture -> D3D9 render state, for WebGL
  // ======================================================================================

  const ATTR = /([\w\-]+)\s*=\s*"([^"]*)"/g;
  const attrs = (s) => { const o = {}; for (const m of s.matchAll(ATTR)) o[m[1]] = m[2]; return o; };

  function summarizeRenderState(t) {
    const out = {};
    const b = /<Blend\s+Enable="(\w+)"\s+Op="D3DBLENDOP_(\w+)"\s+Src="D3DBLEND_(\w+)"\s+Dest="D3DBLEND_(\w+)"/.exec(t);
    out.blend = b && b[1] === 'true' ? [b[3], b[4], b[2]] : null;
    const z = /<ZDepthTest\s+Enable="(\w+)"[^>]*WriteEnable="(\w+)"/.exec(t);
    out.ztest = z ? z[1] === 'true' : true;
    out.zwrite = z ? z[2] === 'true' : true;
    // D3D passes a pixel when alpha * 255 > Ref.
    const a = /<AlphaTest\s+Enable="(\w+)"\s+Ref="(\w+)"/.exec(t);
    out.alphatest = a && a[1] === 'true' ? (parseInt(a[2], 16) + 0.5) / 255 : null;
    const c = /CullMode="D3DCULL_(\w+)"/.exec(t);
    out.cull = c ? c[1] : 'CCW';
    // How the first texture stage mixes the texture with the dyed color, and the second stage
    // (the gloss map: MODULATE4X with Sphere or Gloss coordinates, or DISABLE).
    const stages = [...t.matchAll(/<TssList\s+ColorOp="D3DTOP_(\w+)"[^>]*?TexCoord="(\w+)"/g)];
    out.op = stages[0] ? stages[0][1] : '';
    out.op1 = stages[1] ? stages[1][1] : 'DISABLE';
    out.tc1 = stages[1] ? stages[1][2] : '';
    // The first sampler's addressing (CLAMP on character, monster and item states).
    const ss = /<SsList\s+AddressU="D3DTADDRESS_(\w+)"\s+AddressV="D3DTADDRESS_(\w+)"/.exec(t);
    out.addr = ss ? [ss[1], ss[2]] : ['WRAP', 'WRAP'];
    // Whether the vertex alpha is part of the alpha (the alpha test and blending see): only when
    // the first stage's alpha takes the diffuse (effects, alpha-blend, distant meshes: 13 of 60).
    // Everything else takes the texture's alpha alone (AlphaOp SELECTARG1 TEXTURE).
    const ao = /AlphaOp="D3DTOP_(\w+)"\s+AlphaArg1="D3DTA_(\w+)"\s+AlphaArg2="D3DTA_(\w+)"/.exec(t);
    out.vertexAlpha = !!ao && (ao[1] === 'SELECTARG1' ? ao[2] === 'DIFFUSE' : ao[1] === 'SELECTARG2' ? ao[3] === 'DIFFUSE' : ao[2] === 'DIFFUSE' || ao[3] === 'DIFFUSE');
    // Every texture stage as written, for the lit states (litMaterial): [color op, color arg 1, arg 2,
    // alpha op, alpha arg 1, arg 2, TexCoord], the D3DTOP_ / D3DTA_ names without their prefixes. The
    // client sets them on the device as they are (CRenderStateMgr's stage setter, Renderer2 FUN_1000d508).
    const strip = (v) => String(v || '').replace(/^D3D(TOP|TA)_/, '');
    out.stages = [...t.matchAll(/<TssList\s+([^>]*?)\/?>/g)].map((m) => attrs(m[1])).filter((s) => s.ColorOp)
      .map((s) => [strip(s.ColorOp), strip(s.ColorArg1), strip(s.ColorArg2), strip(s.AlphaOp), strip(s.AlphaArg1), strip(s.AlphaArg2), s.TexCoord || '']);
    // D3D9's fixed-function lighting: <Misc Lighting> (D3DRS_LIGHTING) and <ColorSrc>, read by the client's
    // rs_misc and rs_colorsrc and set on the device as written (CRenderStateMgr::SetRenderState(render_state)):
    // COLORVERTEX, where the diffuse, ambient and emissive colors come from (D3DMCS_COLOR1, the vertex color, or
    // MATERIAL, the state's own D3DMATERIAL9 color) and D3DRS_AMBIENT (the global ambient, 0xAARRGGBB). Missing
    // attributes take the client's defaults: lighting off, COLORVERTEX on, diffuse COLOR1, ambient and emissive
    // MATERIAL, ambient 0. Null when lighting is off.
    const misc = /<Misc\s+([^>]*?)\/?>/.exec(t), src = /<ColorSrc\s+([^>]*?)\/?>/.exec(t);
    const ma = misc ? attrs(misc[1]) : {}, cs = src ? attrs(src[1]) : {};
    const mcs = (v, d) => String(v || d).replace(/^D3DMCS_/, '');
    const mat = (k) => ['R', 'G', 'B', 'A'].map((c) => +cs['Mat' + k + c] || 0);
    out.lighting = ma.Lighting !== 'true' ? null : {
      colorVertex: cs.ColorVertex !== 'false',
      diffuseSrc: mcs(cs.DiffuseMatSrc, 'COLOR1'), ambientSrc: mcs(cs.AmbientMatSrc, 'MATERIAL'), emissiveSrc: mcs(cs.EmissiveMatSrc, 'MATERIAL'),
      diffuse: mat('Diffuse'), ambient: mat('Ambient'), emissive: mat('Emissive'), global: parseInt(cs.Ambient || '0', 16) >>> 0,
    };
    return out;
  }

  // { textures: Map(texture -> [material, render state name, gloss texture, receives the main
  // light, takes the Global color]), states: Map(name -> summary) }. Kept in IndexedDB, keyed by the
  // define files' versions, as it reads ~650 small files.
  // EnableGlbClrOvr (material +0x1b, IsGlobalColorOverrideEnabled): the client multiplies the part by
  // the atmosphere's Global color (a third texture stage, CURRENT x TFACTOR, Renderer2 FUN_1002db23);
  // read as ReceiveMainLight is, "true" only (5 materials say "ture" or "98").
  function materials(packs) {
    return packs.once('materials', async () => {
      const names = [...packs.entries.keys()].filter((n) => n.startsWith('material/_define/') && n.endsWith('.xml'));
      const stamp = 'mat5:' + names.map((n) => { const e = packs.entries.get(n); return n + ':' + e.seed + ':' + e.size; }).join(';');
      const stampHash = await hash(stamp);
      const saved = await idbGet('materials').catch(() => null);
      if (saved && saved.stamp === stampHash) return { textures: new Map(saved.textures), states: new Map(saved.states) };
      const textures = new Map(), states = new Map();
      const texts = await Promise.all(names.map((n) => packs.text(n).then((t) => [n, t || ''])));
      for (const [n, t] of texts) {
        if (n.startsWith('material/_define/render_state/')) {
          states.set(n.split('/').pop().slice(0, -4), summarizeRenderState(t));
        } else if (n.startsWith('material/_define/material/')) {
          const head = /<xml\b([^>]*)>/.exec(t);
          if (!head) continue;
          const a = attrs(head[1]);
          for (const m of t.matchAll(/<TextureDesc\s+Name="([^"]*)"/g)) {
            const k = m[1].toLowerCase();
            if (!textures.has(k)) textures.set(k, [a.Name || '', a.RenderState || '', a.GlossTexture || '', a.ReceiveMainLight === 'true', a.EnableGlbClrOvr === 'true']);
          }
        }
      }
      idbSet('materials', { stamp: stampHash, textures: [...textures], states: [...states] }).catch(() => {});
      return { textures, states };
    });
  }

  async function hash(s) {
    if (root.crypto && crypto.subtle) {
      const h = await crypto.subtle.digest('SHA-1', new TextEncoder().encode(s));
      return [...new Uint8Array(h)].map((b) => b.toString(16).padStart(2, '0')).join('');
    }
    return s.length + ':' + s.slice(-64);
  }

  function renderState(mats, texture) {
    const m = mats.textures.get(texture.toLowerCase());
    if (!m) return null;
    const st = mats.states.get(m[1].toLowerCase()) || summarizeRenderState('');
    return { material: m[0], rs: m[1], gloss: m[2] || '', mainLight: !!m[3], glbOvr: !!m[4], ...st };
  }

  // The atmosphere's Global color (CTimeColorTable::Global, the timetables' slot 3: white by day,
  // 0x516784 at night on the clear table), as the region walker sets it for its time of day
  // (region3d.js). One uniform shared by every part that takes it (glbOvr): the walker's props
  // (propMaterial with a light) and creatures (characterMaterial, skinned). The model viewers on the
  // pages don't take it. A plain { x, y, z }: three.js uploads a vec3 from one.
  const GLOBAL_TINT = { value: { x: 1, y: 1, z: 1 } };
  // The main light's direction for gloss maps read at Gloss coordinates: the client's texture matrix
  // (CScene::GetGlossMappingTextureTransform, debug Renderer2D 10081c0b; CRenderStateMgr::
  // GetGlossTextureTransform reads CAtmosphere::GetMainLightDirection) gives v = 0.5 + 0.49 x N . D,
  // D the way the light travels. Kept as `toward` (toward the light, the drawn space: D = -toward), the
  // same uniform for the walker's props and creatures, both under its mirrored world. Without a walker
  // (the pages' viewers) the fixed directions below the uniform's users name.
  const WALKER_TOWARD = { value: { x: 0.5, y: 1, z: -0.559 } };
  // The walker's light for these: global [r, g, b] (white when null), toward [x, y, z] (left as it is
  // when null). setWalkerLight(null, null) on closing.
  function setWalkerLight(global, toward) {
    const c = global || [1, 1, 1];
    GLOBAL_TINT.value.x = c[0]; GLOBAL_TINT.value.y = c[1]; GLOBAL_TINT.value.z = c[2];
    if (toward) {
      const n = Math.hypot(toward[0], toward[1], toward[2]) || 1;
      WALKER_TOWARD.value.x = toward[0] / n; WALKER_TOWARD.value.y = toward[1] / n; WALKER_TOWARD.value.z = toward[2] / n;
    }
  }

  // ======================================================================================
  // Items
  // ======================================================================================

  const FIELDS = [
    { field: 'File_FieldMesh', label: 'Dropped', folder: '/item/', skeleton: null },
    { field: 'File_MaleMesh', label: 'Worn (male)', folder: '/male/', skeleton: 'gfx/char/human/male/male_framework.frm' },
    { field: 'File_FemaleMesh', label: 'Worn (female)', folder: '/female/', skeleton: 'gfx/char/human/female/female_framework.frm' },
    { field: 'File_GiantMesh', label: 'Worn (giant)', folder: '/giant/', skeleton: 'gfx/char/giant/male/giant_male_framework.frm' },
    { field: 'File_FemaleGiantMesh', label: 'Worn (giant female)', folder: '/giant/', skeleton: 'gfx/char/giant/female/giant_female_framework.frm' },
  ];

  const ENTITIES = { '&lt;': '<', '&gt;': '>', '&quot;': '"', '&apos;': "'", '&amp;': '&' };
  const decodeEntities = (s) => s.replace(/&(lt|gt|quot|apos|amp);/g, (m) => ENTITIES[m]);

  // An item's <Mabi_Item> attributes from itemdb.xml's text (the last row with that ID); with tag,
  // another table's rows (race.xml's <Race>).
  function findRow(text, id, tag) {
    tag = '<' + (tag || 'Mabi_Item');
    const needle = ' ID="' + id + '"';
    let found = null;
    for (let at = text.indexOf(needle); at >= 0; at = text.indexOf(needle, at + 1)) {
      const open = text.lastIndexOf('<', at);
      if (text.startsWith(tag, open) && /\s/.test(text[open + tag.length])) {
        const end = text.indexOf('>', at);
        const row = {};
        for (const m of text.slice(open, end).matchAll(/(\w+)="([^"]*)"/g)) row[m[1]] = decodeEntities(m[2]);
        found = row;
      }
    }
    return found;
  }

  async function itemRow(packs, id) {
    const data = root.GAME_DATA && root.GAME_DATA.files && root.GAME_DATA.files['db/itemdb.xml'];
    if (data) return findRow(data, id);
    const text = await packs.once('itemdb', () => packs.text('db/itemdb.xml'));
    return text ? findRow(text, id) : null;
  }

  function byBase(packs) {
    return packs.once('bases', () => {
      const pmg = new Map(), dds = new Map(), frm = new Map(), set = new Map();
      for (const n of packs.entries.keys()) {
        // Models and skeletons: gfx/char/, and gfx/scene/ (prop races: crystals, barriers, the
        // Manekineko); a gfx/char/ file wins a name both have (findPmg, findRaceFile). Props' .set
        // files (propModel).
        const model = n.startsWith('gfx/char/') || n.startsWith('gfx/scene/');
        if (model && n.endsWith('.pmg')) push(pmg, n.slice(n.lastIndexOf('/') + 1, -4), n);
        else if (n.startsWith('material/') && n.endsWith('.dds')) push(dds, n.slice(n.lastIndexOf('/') + 1, -4), n);
        else if (model && n.endsWith('.frm')) push(frm, n.slice(n.lastIndexOf('/') + 1, -4), n);
        else if (model && n.endsWith('.set')) push(set, n.slice(n.lastIndexOf('/') + 1, -4), n);
      }
      return { pmg, dds, frm, set };
    });
  }
  const push = (m, k, v) => { const a = m.get(k); if (a) a.push(v); else m.set(k, [v]); };
  // Pack names compare as the game writes them, with '\'.
  const bs = (s) => s.replace(/\//g, '\\');
  const cmp = (a, b) => (a < b ? -1 : a > b ? 1 : 0);

  // The model files of that name, best first (in the field's folder, not chapter4, gfx/char/).
  function findPmgs(bases, mesh, f) {
    const paths = bases.pmg.get(mesh.toLowerCase());
    if (!paths) return [];
    return [...paths].sort((a, b) => (!a.includes(f.folder)) - (!b.includes(f.folder)) ||
      a.includes('chapter4') - b.includes('chapter4') || (!a.startsWith('gfx/char/')) - (!b.startsWith('gfx/char/')) || cmp(bs(a), bs(b)));
  }
  const findPmg = (bases, mesh, f) => findPmgs(bases, mesh, f)[0] || null;

  function findDds(bases, name) {
    const paths = bases.dds.get(name.toLowerCase());
    if (!paths) return null;
    return [...paths].sort((a, b) => (!a.startsWith('material/char')) - (!b.startsWith('material/char')) || cmp(bs(a), bs(b)))[0];
  }

  // Dye defaults: App_ColorN is a color id in db/colortable.data, naming a color map
  // (data/color/*.raw, RGBA). The item icons use the map's first pixel (MabiWiki.cpp); the game
  // picks among the map's pixels per item. presets: a few of the map's other colors.
  function colorMaps(packs) {
    return packs.once('colormaps', async () => {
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
        if (!path.startsWith('data/color/')) break; // the distortion maps that follow
        out.set(id, path.slice(5));
      }
      return out;
    });
  }

  async function dyeOf(packs, slot, value) {
    const out = { slot, color: null, rgb: null, presets: [] };
    if (!/^\d+$/.test(value || '')) return out;
    out.color = +value;
    const path = (await colorMaps(packs)).get(out.color);
    const raw = path && await packs.once('raw:' + path, () => packs.read(path));
    if (!raw || raw.length < 4) return out;
    // A pixel's color as the client reads it (CMGSColorMap::PickRGBRandomColor): bytes 0-2 as RGB
    // when the 4th byte is 0, else in the other order (ice, elf_cloth, metal_bright01: 13 maps).
    const hex = (p) => '#' + (raw[p * 4 + 3] ? [2, 1, 0] : [0, 1, 2]).map((c) => raw[p * 4 + c].toString(16).padStart(2, '0')).join('');
    out.rgb = hex(0);
    const pixels = raw.length >> 2;
    for (let i = 0; i < 64 && out.presets.length < 8; i++) {
      const c = hex(Math.floor(i * pixels / 64));
      if (!out.presets.includes(c)) out.presets.push(c);
    }
    return out;
  }

  // A material's gloss map: material/glossmap/<name>.dds (64x64, 0x80 the neutral value).
  function glossTexture(packs, bases, name) {
    return packs.once('gloss:' + name.toLowerCase(), async () => {
      const list = bases.dds.get(name.toLowerCase()) || [];
      const path = list.find((p) => p.includes('/glossmap/')) || list[0];
      if (!path) return null;
      const data = await packs.read(path);
      return packs.noDecode ? null : decodeDds(data);
    });
  }

  async function texture(packs, bases, mats, name) {
    return packs.once('tex:' + name.toLowerCase(), async () => {
      const path = findDds(bases, name);
      if (!path) return { image: null, info: null };
      const data = await packs.read(path);
      const img = packs.noDecode ? null : decodeDds(data);
      return { image: img, info: { path, fmt: img ? img.fmt : null, rs: renderState(mats, name) } };
    });
  }

  // ======================================================================================
  // Item visual effects (<meshdesc> paired XML + gfx/fx/effect/*.xml + tas_uvscroll)
  // ======================================================================================

  function fxParseVec3(str, def) {
    if (!str) return def || [0, 0, 0];
    const p = str.trim().split(/\s+/).map(Number);
    return [Number.isFinite(p[0]) ? p[0] : 0, Number.isFinite(p[1]) ? p[1] : 0, Number.isFinite(p[2]) ? p[2] : 0];
  }

  function fxParseArgb(str) {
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

  function fxAxisAngleMat3(axis, deg) {
    const rad = (deg || 0) * Math.PI / 180;
    const len = Math.hypot(axis[0], axis[1], axis[2]);
    if (!rad || len < 1e-6) return [1, 0, 0, 0, 1, 0, 0, 0, 1];
    const x = axis[0] / len, y = axis[1] / len, z = axis[2] / len;
    const c = Math.cos(rad), s = Math.sin(rad), t = 1 - c;
    return [
      t * x * x + c, t * x * y - s * z, t * x * z + s * y,
      t * x * y + s * z, t * y * y + c, t * y * z - s * x,
      t * x * z - s * y, t * y * z + s * x, t * z * z + c,
    ];
  }

  function parseMeshDesc(xmlText) {
    const effects = [], uvScrolls = [];
    if (!xmlText) return { effects, uvScrolls };
    for (const tm of xmlText.matchAll(/<Texture\b([^>]*)\/?>/gi)) {
      const a = attrs(tm[1]);
      if ((a.tas_classname || '').toLowerCase().includes('uvscroll') && a.name) {
        const uSpeed = +(a.u_speed || 0) || 0, vSpeed = +(a.v_speed || 0) || 0;
        if (uSpeed || vSpeed) uvScrolls.push({ name: a.name.trim().toLowerCase(), uSpeed, vSpeed });
      }
    }
    if (xmlText.includes('<Effect')) {
      const add = (em) => {
        const a = attrs(em[1]);
        if (!a.effect_name || a.manual_start_only === 'true') return;
        effects.push({
          effectName: a.effect_name.trim(),
          parent: (a.parent || 'com').trim(),
          offset: fxParseVec3(a.offset, [0, 0, 0]),
          rotMat: fxAxisAngleMat3(fxParseVec3(a.rot_axis, [0, 0, 0]), +(a.rot_angle || 0) || 0),
        });
      };
      let grouped = false;
      for (const gm of xmlText.matchAll(/<EffectGroup\b([^>]*)>([\s\S]*?)<\/EffectGroup>/gi)) {
        grouped = true;
        if (attrs(gm[1]).play === '0') continue;
        for (const em of gm[2].matchAll(/<Effect\b([^>]*)\/?>/gi)) add(em);
      }
      if (!grouped) for (const em of xmlText.matchAll(/<Effect\b([^>]*)\/?>/gi)) add(em);
    }
    return { effects, uvScrolls };
  }

  function fxScalarCtrl(block, tag, defVal) {
    const m = new RegExp('<' + tag + '\\b([^>]*)>([^<]*)</' + tag + '>', 'i').exec(block);
    if (!m) return { base: defVal, min: 1, max: 1, variance: false };
    const a = attrs(m[1]), nums = m[2].trim().split(/\s+/).map(Number).filter(Number.isFinite);
    const base = nums.length >= 2 ? nums[1] : (nums.length === 1 ? nums[0] : defVal);
    return { base, variance: a.variance === '1', min: Number.isFinite(+a.min) ? +a.min : 1, max: Number.isFinite(+a.max) ? +a.max : 1 };
  }

  function fxSampleCtrl(c) {
    return !c ? 0 : !c.variance ? c.base : c.base * (c.min + Math.random() * (c.max - c.min));
  }

  function fxFloatCurve(block, tag) {
    const m = new RegExp('<' + tag + '\\b[^>]*>([^<]*)</' + tag + '>', 'i').exec(block);
    if (!m) return null;
    const nums = m[1].trim().split(/\s+/).map(Number).filter(Number.isFinite), pts = [];
    for (let i = 0; i + 1 < nums.length; i += 2) pts.push({ t: nums[i], v: nums[i + 1] });
    pts.sort((a, b) => a.t - b.t);
    return pts.length ? pts : null;
  }

  function fxColorCurve(block, tag) {
    const m = new RegExp('<' + tag + '\\b[^>]*>([^<]*)</' + tag + '>', 'i').exec(block);
    if (!m) return null;
    const toks = m[1].trim().split(/\s+/).filter(Boolean), pts = [];
    for (let i = 0; i + 1 < toks.length; i += 2) {
      const t = Number(toks[i]);
      if (!Number.isFinite(t)) continue;
      const c = fxParseArgb(toks[i + 1]);
      pts.push({ t, r: c[0], g: c[1], b: c[2], a: c[3] });
    }
    pts.sort((a, b) => a.t - b.t);
    return pts.length ? pts : null;
  }

  function fxEvalFloat(pts, t, def) {
    if (!pts || !pts.length) return def;
    if (t <= pts[0].t) return pts[0].v;
    const last = pts[pts.length - 1];
    if (t >= last.t) return last.v;
    for (let i = 0; i + 1 < pts.length; i++) {
      if (t <= pts[i + 1].t) {
        const s = pts[i + 1].t - pts[i].t;
        return pts[i].v + (pts[i + 1].v - pts[i].v) * (s > 0 ? (t - pts[i].t) / s : 0);
      }
    }
    return last.v;
  }

  function fxEvalColor(pts, t, out) {
    if (!pts || !pts.length) { out[0] = out[1] = out[2] = out[3] = 1; return; }
    if (t <= pts[0].t) { out[0] = pts[0].r; out[1] = pts[0].g; out[2] = pts[0].b; out[3] = pts[0].a; return; }
    const last = pts[pts.length - 1];
    if (t >= last.t) { out[0] = last.r; out[1] = last.g; out[2] = last.b; out[3] = last.a; return; }
    for (let i = 0; i + 1 < pts.length; i++) {
      if (t <= pts[i + 1].t) {
        const a = pts[i], b = pts[i + 1], s = b.t - a.t, f = s > 0 ? (t - a.t) / s : 0;
        out[0] = a.r + (b.r - a.r) * f; out[1] = a.g + (b.g - a.g) * f; out[2] = a.b + (b.b - a.b) * f; out[3] = a.a + (b.a - a.a) * f;
        return;
      }
    }
    out[0] = last.r; out[1] = last.g; out[2] = last.b; out[3] = last.a;
  }

  function fxParseTexture(block) {
    const m = /<Texture\b([^>]*)\/?>/i.exec(block);
    if (!m) return null;
    const a = attrs(m[1]), name = (a.texture || '').trim().toLowerCase();
    if (!name) return null;
    const tas = (a.tas_classname || '').toLowerCase();
    const cols = Math.max(1, +(a.column || 1) || 1), rows = Math.max(1, +(a.row || 1) || 1);
    if (tas.includes('dynamicgrid')) {
      const tw = Math.max(1, +(a.tex_width || 512) || 512), th = Math.max(1, +(a.tex_height || 512) || 512);
      const rw = Math.max(1, +(a.width || tw) || tw), rh = Math.max(1, +(a.height || th) || th);
      const cw = rw / cols, ch = rh / rows;
      return { name, mode: 'dyn', cols, rows, u0: (+(a.x || 0) || 0) / tw, v0: (+(a.y || 0) || 0) / th, du: cw / tw, dv: ch / th,
        aspect: Math.min(2.5, Math.max(0.4, ch / Math.max(1e-3, cw))),
        fps: Math.max(0, +(a.ani_loop_per_sec || 0) || 0), randomFrame: +(a.ani_start_frame || 0) < 0 };
    }
    if (tas.includes('grid')) {
      return { name, mode: 'grid', cols, rows, u0: (+(a.x || 0) || 0) / cols, v0: (+(a.y || 0) || 0) / rows, du: 1 / cols, dv: 1 / rows,
        aspect: 1, fps: 0, randomFrame: false };
    }
    return { name, mode: 'full', cols: 1, rows: 1, u0: 0, v0: 0, du: 1, dv: 1, aspect: 1, fps: 0, randomFrame: false };
  }

  function fxParseEmitterBlock(block) {
    const moveM = /<EmitterShapeMove\b[^>]*>([^<]*)<\/EmitterShapeMove>/i.exec(block);
    let moveOffset = [0, 0, 0];
    if (moveM) {
      const nums = moveM[1].trim().split(/\s+/).map(Number).filter(Number.isFinite);
      if (nums.length >= 4) moveOffset = [nums[1], nums[2], nums[3]];
    }
    const shapeM = /<EmitterShape\b([^>]*)(?:\/>|>([^<]*)<\/EmitterShape>)/i.exec(block);
    let shape = { kind: 'point', radius: 0, rad3: [0, 0, 0], areaType: 1, width: 0, height: 0, points: null, segLens: null, totalLen: 0, pos: [0, 0, 0] };
    if (shapeM) {
      const sa = attrs(shapeM[1]), cls = (sa.classname || '').toLowerCase(), bodyText = (shapeM[2] || '').trim();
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
        points, segLens, totalLen, pos: fxParseVec3(sa.position, [0, 0, 0]),
      };
    }
    const emRange = fxScalarCtrl(block, 'EmissionOuterRangeController', 360).base;
    const layers = [];
    for (const m of block.matchAll(/<EffectType\b([^>]*)>([\s\S]*?)<\/EffectType>/gi)) {
      const ea = attrs(m[1]), cls = (ea.classname || '').toLowerCase(), body = m[2];
      const tex = fxParseTexture(body);
      if (!tex) continue;
      const isParticle = cls.includes('particle');
      const isBeam = cls.includes('beam');
      const isBillboard = cls.includes('billboard') || cls.includes('glare');
      if (!isParticle && !isBeam && !isBillboard && !cls.includes('disk') && !cls.includes('cylinder')) continue;
      const pivNums = (ea.pivot || '').trim().split(/\s+/).map(Number).filter(Number.isFinite);
      const pivot = pivNums.length >= 2 ? [pivNums[0], pivNums[1]] : [0.5, 0.5];
      const colorCurve = fxColorCurve(body, 'Color');
      const colorTagM = /<Color\b([^>]*)>/i.exec(body);
      const colorRepeat = colorTagM ? attrs(colorTagM[1]).repeat === '1' : false;
      const baseColor = colorCurve && colorCurve.length ? [colorCurve[0].r, colorCurve[0].g, colorCurve[0].b, colorCurve[0].a] : [1, 1, 1, 1];
      const sizeCurve = fxFloatCurve(body, 'Size');
      const sizeTagM = /<Size\b([^>]*)>/i.exec(body);
      const sizeRepeat = sizeTagM ? attrs(sizeTagM[1]).repeat === '1' : false;
      layers.push({
        kind: isParticle ? 'particle' : isBeam ? 'beam' : 'billboard',
        pivot,
        gravityScale: +(ea.gravity_scale || 0) || 0,
        life: fxScalarCtrl(body, 'Life', 1400),
        rate: fxScalarCtrl(body, 'Number', 8),
        size: fxScalarCtrl(body, 'Size', isParticle ? 10 : 28),
        sizeCurve, sizeRepeat,
        speed: fxScalarCtrl(body, 'Speed', 0),
        angle: fxScalarCtrl(body, 'Angle', 0),
        spin: fxScalarCtrl(body, 'Spin', 0),
        baseColor, colorCurve, colorRepeat,
        colorOverLife: fxColorCurve(body, 'ColorOverLife'),
        sizeOverLife: fxFloatCurve(body, 'SizeOverLife'),
        tex,
      });
    }
    return { moveOffset, shape, emRange, layers };
  }

  async function resolveEffectDefs(packs, effectNames) {
    const cache = packs.once('mwv_fx_cache', () => ({
      defs: new Map(),
      scanned: new Set(),
      files: [...packs.entries.keys()].filter((n) => n.startsWith('gfx/fx/effect/') && n.endsWith('.xml')),
    }));
    const needed = [...new Set(effectNames.map((n) => n.toLowerCase()))];
    const missing = () => needed.filter((n) => !cache.defs.has(n));
    let rem = missing();
    if (!rem.length) return cache.defs;
    const tokens = new Set();
    for (const n of rem) for (const tok of n.split(/[_\-\s]+/)) if (tok.length >= 3) tokens.add(tok);
    const unscanned = cache.files.filter((f) => !cache.scanned.has(f));
    unscanned.sort((a, b) => {
      const score = (f) => { let s = f.endsWith('/etc.xml') ? 2 : 0; for (const t of tokens) if (f.includes(t)) s += 5; return s; };
      return score(b) - score(a);
    });
    const reOpen = /<([\w\-]+)\b[^>]*\bclassname="CEmitterType[^"]*"[^>]*>/gi;
    for (let i = 0; i < unscanned.length && rem.length; i += 20) {
      const texts = await Promise.all(unscanned.slice(i, i + 20).map((f) => packs.text(f).then((t) => [f, t || ''])));
      for (const [f, t] of texts) {
        cache.scanned.add(f);
        if (!t) continue;
        reOpen.lastIndex = 0;
        let m;
        while ((m = reOpen.exec(t)) !== null) {
          const name = (attrs(m[0]).name || '').trim().toLowerCase();
          if (!name || cache.defs.has(name)) continue;
          const close = '</' + m[1] + '>', end = t.indexOf(close, m.index + m[0].length);
          if (end >= 0) cache.defs.set(name, fxParseEmitterBlock(t.slice(m.index, end + close.length)));
        }
      }
      rem = missing();
    }
    return cache.defs;
  }

  function fxSampleShape(shape, out) {
    out[0] = shape.pos[0]; out[1] = shape.pos[1]; out[2] = shape.pos[2];
    if (shape.kind === 'line' && shape.points && shape.points.length >= 2) {
      const pts = shape.points;
      if (shape.totalLen > 1e-6) {
        let d = Math.random() * shape.totalLen, idx = 0;
        while (idx + 1 < shape.segLens.length && d > shape.segLens[idx]) { d -= shape.segLens[idx]; idx++; }
        const t = shape.segLens[idx] > 1e-6 ? d / shape.segLens[idx] : 0;
        const a = pts[idx], b = pts[idx + 1];
        out[0] += a[0] + (b[0] - a[0]) * t; out[1] += a[1] + (b[1] - a[1]) * t; out[2] += a[2] + (b[2] - a[2]) * t;
      } else {
        out[0] += pts[0][0]; out[1] += pts[0][1]; out[2] += pts[0][2];
      }
    } else if (shape.kind === 'circle' && shape.radius > 0) {
      const th = Math.random() * Math.PI * 2, r = (shape.areaType ? Math.sqrt(Math.random()) : 1) * shape.radius;
      out[0] += Math.cos(th) * r; out[2] += Math.sin(th) * r;
    } else if (shape.kind === 'sphere' && (shape.rad3[0] > 0 || shape.rad3[1] > 0 || shape.rad3[2] > 0)) {
      const u = Math.random() * 2 - 1, th = Math.random() * Math.PI * 2, sc = shape.areaType ? Math.cbrt(Math.random()) : 1;
      const s = Math.sqrt(1 - u * u) * sc;
      out[0] += Math.cos(th) * s * shape.rad3[0]; out[1] += u * sc * shape.rad3[1]; out[2] += Math.sin(th) * s * shape.rad3[2];
    } else if (shape.kind === 'hemisphere' && (shape.rad3[0] > 0 || shape.rad3[1] > 0 || shape.rad3[2] > 0)) {
      const u = Math.random(), th = Math.random() * Math.PI * 2, sc = shape.areaType ? Math.cbrt(Math.random()) : 1;
      const s = Math.sqrt(1 - u * u) * sc;
      out[0] += Math.cos(th) * s * shape.rad3[0]; out[1] += u * sc * shape.rad3[1]; out[2] += Math.sin(th) * s * shape.rad3[2];
    } else if (shape.kind === 'rect') {
      out[0] += (Math.random() - 0.5) * (shape.width || 10); out[2] += (Math.random() - 0.5) * (shape.height || 10);
    }
  }

  async function loadVariantEffects(packs, path, skel, out) {
    const xmlPath = path.slice(0, -4) + '.xml';
    if (!packs.has(xmlPath)) return { effects: [], uvScrolls: [] };
    const xmlText = await packs.text(xmlPath);
    const desc = parseMeshDesc(xmlText);
    const effects = [];
    if (desc.effects.length) {
      const defs = await resolveEffectDefs(packs, desc.effects.map((x) => x.effectName));
      for (const spec of desc.effects) {
        const def = defs.get(spec.effectName.toLowerCase());
        if (!def || !def.layers.length) continue;
        const bKey = skel ? (boneKey(skel, spec.parent) || boneKey(skel, 'com')) : null;
        const mat = (bKey && skel && skel.get(bKey)) || IDENTITY;
        for (const layer of def.layers) {
          const tn = layer.tex.name;
          if (tn && !(tn in out.textures)) {
            const t = await texture(packs, out.bases, out.mats, tn);
            out.textures[tn] = t.image;
            out.texinfo[tn] = t.info;
          }
        }
        effects.push({ boneKey: bKey || boneName(spec.parent), mat, offset: spec.offset, rotMat: spec.rotMat, def });
      }
    }
    return { effects, uvScrolls: desc.uvScrolls };
  }

  // One model file, placed with the skeleton when worn: model = BoneWorld(bone) x minor x v; dropped
  // (no skeleton): inverse(root turn) x minor x v.
  // withSkin: each mesh also gets skin (per vertex: the skin entry's weight, or -1 without one).
  // skel may be a function of the file's parts that picks the skeleton. A part whose bone the
  // skeleton lacks (boneKey) is left out and counted in hidden: its place is relative to that bone.
  // statics (props, setStatics): { flags: Map(lower-case part name -> .set mesh-record flag), posed:
  // Map(bone key -> posed world) }. A part whose record has flag 0 is a static mesh: the game places it
  // once, on its bone's pose in the prop's animation at time zero (posed x minor), not the bind pose.
  // Like every part it needs its bone: with none in the skeleton it is left out (the game never links it).
  async function convertMesh(packs, path, skel, out, withSkin, statics) {
    const d = await packs.read(path);
    if (!d) return null;
    const { parts, problem, dv } = parsePmg(d);
    if (problem && root.console) console.warn('[MabiWikiViewer]', path, problem, '(kept ' + parts.length + ' parts)');
    if (typeof skel === 'function') skel = await skel(parts);
    // Dropped: the parts hang off a root bone (com) whose minor carries the root's own turn (90°
    // about Z on nearly every item). Without a skeleton that turn is undone, so the parts keep
    // their places relative to each other and the model stands the way it was made.
    const rootPart = !skel && parts.find((m) => boneName(m.bone) === 'com');
    const unturn = rootPart ? Float64Array.from([0, 1, 2, 3].flatMap((r) => (r < 3 ? [0, 1, 2].map((c) => rootPart.minor[c * 4 + r]).concat(0) : [0, 0, 0, 1]))) : null;
    const meshes = [];
    let hidden = 0;
    // The part's bone, else its joint (a part on bone "4" has joint "head").
    const keyOf = (m) => (skel ? boneKey(skel, m.bone) ?? (m.joint ? boneKey(skel, m.joint) : null) : null);
    for (const m of parts) {
      const key = keyOf(m);
      // Parts the game never links (helpers: footsteps discs, boxes) and parts with no bone here.
      if ((skel && key == null) || !m.linked || /footsteps/i.test(m.bone)) { hidden++; continue; }
      const n = m.vertexCount;
      const pos = new Float32Array(n * 3), nrm = new Float32Array(n * 3), uv = new Float32Array(n * 2), col = new Uint8Array(n * 4);
      // Placed as the game places it (CTransformer::Calc): BoneWorld x minor, or BoneWorld alone
      // when the minor is the identity. Without a skeleton (dropped), minor alone. A static part
      // (statics): its bone's time-zero pose x minor.
      const posed = skel && statics && statics.flags.get(m.name.toLowerCase()) === 0 ? statics.posed.get(key) : null;
      const X = posed ? mul4(posed, Float64Array.from(m.minor))
        : skel ? mul4(skel.get(key), Float64Array.from(m.minor)) : unturn ? mul4(unturn, Float64Array.from(m.minor)) : Float64Array.from(m.minor);
      // Left out too: a part whose matrix isn't finite (NaN minors: female_3rd_newbie_bss_flat),
      // and a part whose texture name is garbage bytes (13th-anniversary wings' black plane002).
      if (!X.every(Number.isFinite) || (m.texture && /[^\x20-\x7e]/.test(m.texture))) { hidden++; continue; }
      for (let i = 0; i < n; i++) {
        const at = m.vertexAt + i * 36;
        const x = dv.getFloat32(at, true), y = dv.getFloat32(at + 4, true), z = dv.getFloat32(at + 8, true);
        const nx = dv.getFloat32(at + 12, true), ny = dv.getFloat32(at + 16, true), nz = dv.getFloat32(at + 20, true);
        if (X) {
          pos[i * 3] = X[0] * x + X[1] * y + X[2] * z + X[3];
          pos[i * 3 + 1] = X[4] * x + X[5] * y + X[6] * z + X[7];
          pos[i * 3 + 2] = X[8] * x + X[9] * y + X[10] * z + X[11];
          const qx = X[0] * nx + X[1] * ny + X[2] * nz, qy = X[4] * nx + X[5] * ny + X[6] * nz, qz = X[8] * nx + X[9] * ny + X[10] * nz;
          const l = Math.max(1e-6, Math.sqrt(qx * qx + qy * qy + qz * qz));
          nrm[i * 3] = qx / l; nrm[i * 3 + 1] = qy / l; nrm[i * 3 + 2] = qz / l;
        } else {
          pos[i * 3] = x; pos[i * 3 + 1] = y; pos[i * 3 + 2] = z;
          nrm[i * 3] = nx; nrm[i * 3 + 1] = ny; nrm[i * 3 + 2] = nz;
        }
        const c = dv.getUint32(at + 24, true);
        col[i * 4] = (c >>> 16) & 255; col[i * 4 + 1] = (c >>> 8) & 255; col[i * 4 + 2] = c & 255; col[i * 4 + 3] = c >>> 24;
        uv[i * 2] = dv.getFloat32(at + 28, true); uv[i * 2 + 1] = dv.getFloat32(at + 32, true);
      }
      // Triangles, without any that point past the vertices.
      const tri = [];
      for (let i = 0; i < m.faces.length; i += 3) {
        if (m.faces[i] < n && m.faces[i + 1] < n && m.faces[i + 2] < n) tri.push(m.faces[i], m.faces[i + 1], m.faces[i + 2]);
      }
      if (m.texture && !(m.texture in out.textures)) {
        const t = await texture(packs, out.bases, out.mats, m.texture);
        out.textures[m.texture] = t.image;
        out.texinfo[m.texture] = t.info;
        // Its material's gloss map (material/glossmap/<GlossTexture>.dds), for the second stage.
        const g = t.info && t.info.rs && t.info.rs.gloss;
        if (g && !(('gloss:' + g) in out.textures)) out.textures['gloss:' + g] = await glossTexture(packs, out.bases, g);
      }
      // A static part follows no animation after it is placed (boneKey null).
      const mesh = { name: m.name, bone: m.bone, joint: m.joint, boneKey: posed ? null : key, worldMat: X, stat: m.stat, part: m.part, colormap: m.colormap, texture: m.texture,
        key1: m.key1, key2: m.key2, sub: m.sub, alpha: !!m.alpha, pos, nrm, uv, col, idx: Uint16Array.from(tri), verts: n, tris: tri.length / 3 };
      // Welding entries (pleione::welding, 16 bytes: u16 vertex, pad, i32 group, f32 weight,
      // i32 smooth): skin[v] is the weight (-1 for none), weld[v] 1 when it takes part (group 0),
      // smooth[v] 1 when its normal and color are averaged too. Worn parts also keep their placement
      // (matrix: BoneWorld x minor), their minor and their vertices as the file has them (raw, rawNrm):
      // body proportions scale a part about its own pivot (scaleBodyPart).
      if (withSkin) {
        mesh.matrix = X;
        mesh.minor = m.minor;
        mesh.raw = new Float32Array(n * 3);
        mesh.rawNrm = new Float32Array(n * 3);
        for (let i = 0; i < n; i++) {
          const at = m.vertexAt + i * 36;
          for (let k = 0; k < 3; k++) { mesh.raw[i * 3 + k] = dv.getFloat32(at + 4 * k, true); mesh.rawNrm[i * 3 + k] = dv.getFloat32(at + 12 + 4 * k, true); }
        }
        mesh.skin = new Float32Array(n).fill(-1);
        mesh.weld = new Uint8Array(n);
        mesh.smooth = new Uint8Array(n);
        for (let k = 0; k < m.skinCount; k++) {
          const at = m.skinAt + 16 * k, v = dv.getUint16(at, true);
          if (v >= n) continue;
          mesh.skin[v] = dv.getFloat32(at + 8, true);
          mesh.weld[v] = dv.getInt32(at + 4, true) === 0 ? 1 : 0;
          mesh.smooth[v] = dv.getInt32(at + 12, true) ? 1 : 0;
        }
      }
      meshes.push(mesh);
    }
    return { file: path, meshes, hidden, skeleton: skel && skel.path || null, _skel: skel || null };
  }

  // The skeleton an item's worn model goes on: the body's (frm), unless its parts use bones that one
  // lacks and the model has its own. Nao's clothes are made for her skeleton (gfx/char/human/nao),
  // and accessories with moving parts bring theirs (<model>_framework.frm). Candidates: the body's,
  // the Framework of a race.xml race with this DefaultMesh, those named after the model, those in
  // its folder. The one with the fewest of the parts' bones missing (same names only) wins; ties
  // go to the earlier. Each skeleton Map gets its path.
  async function itemSkeleton(packs, bases, path, parts, frm) {
    const load = (p) => packs.once('frm:' + p, async () => { const s = parseFrm(await packs.read(p)); s.path = p; return s; });
    const used = [...new Set(parts.map((m) => boneName(m.bone)))];
    const missing = (s) => used.filter((b) => !s.has(b)).length;
    const body = await load(frm);
    if (!missing(body)) return body;
    const dir = path.slice(0, path.lastIndexOf('/') + 1), base = path.slice(dir.length, -4);
    const races = (root.GAME_DATA && root.GAME_DATA.files && root.GAME_DATA.files['db/race.xml']) ||
      await packs.once('racedb', () => packs.text('db/race.xml')) || '';
    const cands = [];
    const at = new RegExp('<Race\\b[^>]*\\bDefaultMesh="' + base.replace(/[.*+?^${}()|[\]\\]/g, '\\$&') + '"[^>]*>', 'gi');
    for (const m of races.matchAll(at)) {
      const fw = /\bFramework="([^"]*)"/.exec(m[0]);
      const p = fw && findRaceFile(bases.frm.get(fw[1].trim().toLowerCase()), path);
      if (p) cands.push(p);
    }
    // Named after the model (female_nao_toy_h01 -> female_nao_toy_h01_framework), or the model
    // named after it (acc_c4_shoulderpuppet_macha -> acc_c4_shoulderpuppet, longest first); then
    // the rest of its folder, whose generic bones (Bone01) would otherwise fit anything.
    const named = [], prefix = [], near = [];
    for (const [name, list] of bases.frm) {
      for (const p of list) {
        if (name.startsWith(base)) named.push(p);
        else if (name.length >= 6 && base.startsWith(name)) prefix.push(p);
        else if (p.startsWith(dir) && !p.slice(dir.length).includes('/')) near.push(p);
      }
    }
    const byName = (a, b) => cmp(bs(a), bs(b));
    const longest = (a, b) => b.length - a.length || byName(a, b);
    cands.push(...named.sort(byName), ...prefix.sort(longest), ...near.sort(byName));
    let best = body, fewest = missing(body);
    for (const p of cands) {
      if (p === frm) continue;
      const s = await load(p), n = missing(s);
      if (n < fewest) { best = s; fewest = n; }
      if (!n) break;
    }
    return best;
  }

  // The item's models: { id, colors, dyes, variants, textures: { name: { w, h, px } | null },
  // texinfo }, or null when the item isn't in itemdb.
  async function convertItem(packs, id, row) {
    row = row || await itemRow(packs, id);
    if (!row) return null;
    const bases = byBase(packs), mats = await materials(packs);
    const out = { id: String(id), colors: [1, 2, 3].map((i) => row['App_Color' + i] || ''), dyes: [], variants: [], wearType: row.App_WearType || '',
      textures: {}, texinfo: {}, bases, mats };
    const files = [];
    for (const f of FIELDS) {
      let v = (row[f.field] || '').trim();
      if (v.startsWith(';')) v = v.slice(1).split('<')[0];
      if (!v) continue;
      // The best file of that name that reads (a female copy of tool_c4_tinyharp_01 has no parts;
      // the shared one does).
      let path = null, mesh = null;
      for (const p of findPmgs(bases, v, f)) {
        const skel = f.skeleton ? (parts) => itemSkeleton(packs, bases, p, parts, f.skeleton) : null;
        const m = await convertMesh(packs, p, skel, out);
        if (m && (m.meshes.length || m.hidden)) { path = p; mesh = m; break; }
      }
      if (!path || files.includes(path)) continue;
      files.push(path);
      const fx = await loadVariantEffects(packs, path, mesh._skel, out);
      delete mesh._skel;
      out.variants.push({ field: f.field, label: f.label, mesh: v, ...mesh, effects: fx.effects, uvScrolls: fx.uvScrolls });
    }
    for (let i = 0; i < 3; i++) out.dyes.push(await dyeOf(packs, i + 1, out.colors[i]));
    delete out.bases; delete out.mats;
    return out;
  }

  // ======================================================================================
  // Races (monsters, NPCs)
  // ======================================================================================
  // A db/race.xml row names its model: DefaultMesh (a .pmg under gfx/char/, by file name) on the
  // skeleton Framework (a .frm, by file name). FirstCreateStript gives what it wears and holds:
  // additemex(id:A|B col1:RRGGBB col2:.. col3:.. pocket:N) puts item A in pocket N with those
  // colors, setface(sc:N ...) sets the skin color (a db/color.xml palette number) and ft the face
  // item. Races without a DefaultMesh (imps, ogres, zombies) get their body from the pocket 5 item.
  // The body colors themselves come from the server: race.xml has none, so monsters show their
  // textures' own grey unless options.colors gives them (pets: db/pet/petracedesc.xml has them).

  // The pockets drawn, and what they are.
  const POCKETS = { 3: 'Face', 4: 'Hair', 5: 'Clothes', 6: 'Gloves', 7: 'Shoes', 8: 'Head', 9: 'Robe', 10: 'Right hand', 12: 'Left hand' };

  async function raceRow(packs, id) {
    const data = root.GAME_DATA && root.GAME_DATA.files && root.GAME_DATA.files['db/race.xml'];
    if (data) return findRow(data, id, 'Race');
    const text = await packs.once('racedb', () => packs.text('db/race.xml'));
    return text ? findRow(text, id, 'Race') : null;
  }

  // 'RRGGBB', 'AARRGGBB' or '#rrggbb' -> '#rrggbb', else null.
  const hexColor = (v) => (/^#?(?:[0-9a-f]{2})?[0-9a-f]{6}$/i.test(v || '') ? '#' + v.slice(-6).toLowerCase() : null);

  // FirstCreateStript -> { items: [{ id, pocket, colors }], face: { sc, ft, ... } }. Alternatives
  // (id:A|B, sc:16|17) are picked at random by the server; the first is taken.
  function parseRaceScript(s) {
    const out = { items: [], face: {} };
    s = decodeEntities(s || '');
    for (const m of s.matchAll(/additemex\s*\(([^)]*)\)/gi)) {
      const a = {};
      for (const kv of m[1].matchAll(/(\w+)\s*:\s*([^\s)]+)/g)) a[kv[1].toLowerCase()] = kv[2].split('|')[0];
      if (!/^\d+$/.test(a.id || '') || !(a.pocket in POCKETS)) continue;
      out.items.push({ id: a.id, pocket: +a.pocket, colors: [a.col1, a.col2, a.col3].map(hexColor) });
    }
    for (const m of s.matchAll(/setface\s*\(([^)]*)\)/gi)) {
      for (const kv of m[1].matchAll(/(\w+)\s*:\s*([^\s)]+)/g)) out.face[kv[1].toLowerCase()] = kv[2].split('|')[0];
    }
    return out;
  }

  // db/color.xml's system palette: number -> '#rrggbb' (skin colors, setface sc).
  function sysPalette(packs) {
    return packs.once('syspalette', async () => {
      const t = await packs.text('db/color.xml');
      const out = new Map();
      for (const m of (t || '').matchAll(/<MabiSysPalette\s[^>]*?number="(\d+)"\s+RGB="(\w+)"/g)) out.set(+m[1], hexColor(m[2]));
      return out;
    });
  }

  // A pet's colors from db/pet/petracedesc.xml (Color1..3), or null.
  async function petColors(packs, id) {
    const t = await packs.once('petracedesc', () => packs.text('db/pet/petracedesc.xml'));
    const m = t && new RegExp('<Pet\\s+ID\\s*=\\s*"' + id + '"[^>]*>').exec(t);
    if (!m) return null;
    const a = {};
    for (const kv of m[0].matchAll(/(\w+)\s*=\s*"([^"]*)"/g)) a[kv[1]] = kv[2];
    const c = [a.Color1, a.Color2, a.Color3].map(hexColor);
    return c.some(Boolean) ? c.map((x) => x || '#808080') : null;
  }

  // Every bone of a .frm in file order: { key (name without _/-, lower case), parent, world (#2),
  // local (#3, bone relative to its parent) }. world(b) = world(parent) x local(b).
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
      bones.push({ key: cstr(d, R + 0xc0, 32).replace(/^[_-]+/, '').toLowerCase(), parent: parent === 255 ? -1 : parent,
        world: mat(0x40), local: mat(0x80) });
    }
    return bones;
  }

  function findRaceFile(list, near) {
    if (!list) return null;
    const dir = near ? near.slice(0, near.lastIndexOf('/') + 1) : '';
    return [...list].sort((a, b) => (!a.startsWith(dir)) - (!b.startsWith(dir)) || a.includes('/custom/') - b.includes('/custom/') ||
      cmp(bs(a), bs(b)))[0];
  }

  // Which of an item's worn models a race wears: by its skeleton, then its gender (1 female).
  function itemFieldsFor(framework, gender) {
    const f = framework.toLowerCase(), female = gender === '1' || /female/.test(f);
    if (/giant/.test(f)) return female ? ['File_FemaleGiantMesh', 'File_GiantMesh'] : ['File_GiantMesh', 'File_FemaleGiantMesh'];
    return female ? ['File_FemaleMesh', 'File_MaleMesh'] : ['File_MaleMesh', 'File_FemaleMesh'];
  }

  // The race's model: { id, name, raceDesc, framework, mesh, bones, groups, parts, textures, texinfo,
  // dyes (the body's colors 1-3), skin, hair, colorSource }, or null when the race isn't in race.xml.
  // groups[0] is the race's own mesh; the others are the items it wears. Each part has group,
  // boneIndex, visible, and its vertices in the skeleton's bind pose.
  // opts (all optional): row, colors and skin (above); equipment: more items to wear, [{ id, pocket,
  // colors: ['#rrggbb' | null x3] }], after the script's (an item takes its pocket when nothing
  // before it filled the pocket with parts); equipmentMode 'replace': those items alone, as the
  // server dresses an NPC or a player (no FirstCreateStript items, no default face); proportions:
  // { height, fatness, upper, lower } as npc.xml's <scale> writes them, giving bodyShape (the
  // model's bodyShape: its height factor and per-bone thickness); face: { eyeColor, eyeOffset,
  // mouthOffset } (faceLook: the eyes' dye and where the eye and mouth frames sit in the face
  // texture); cache: keep each model file's parts for the session (makeCreature shares them).
  // proportions.uniform: the height factor alone (no per-joint factors). The four player skeletons
  // (race.xml Framework) are the only ones the per-joint factors apply to.
  const HUMAN_SKELETON = /^(giant_)?(fe)?male_framework$/i;
  async function convertRace(packs, id, row, opts) {
    opts = opts || {};
    row = row || await raceRow(packs, id);
    if (!row) return null;
    const bases = byBase(packs), mats = await materials(packs);
    const out = { id: String(row.ID || id), name: row.EnglishName || '', raceDesc: (row.RaceDesc || '').toLowerCase(),
      framework: null, mesh: null, bones: [], groups: [], parts: [], hidden: 0, textures: {}, texinfo: {}, bases, mats };
    const fw = findRaceFile(bases.frm.get((row.Framework || '').trim().toLowerCase()));
    const meshName = (row.DefaultMesh || '').trim();
    const meshPath = meshName && findRaceFile(bases.pmg.get(meshName.toLowerCase()), fw);
    out.framework = fw && findRaceFile(bases.frm.get((row.Framework || '').trim().toLowerCase()), meshPath);
    out.mesh = meshPath || null;
    const skelData = out.framework ? await packs.read(out.framework) : null;
    out.bones = parseSkeleton(skelData);
    const skel = parseFrm(skelData);
    const boneIndex = new Map(out.bones.map((b, i) => [b.key, i]));
    const replacing = opts.equipmentMode === 'replace';
    const script = parseRaceScript(replacing ? null : row.FirstCreateStript);
    const palette = await sysPalette(packs);
    const humanoid = /(^|_)(fe)?male_framework/i.test(row.Framework || '');

    // Body colors: options.colors, else the pet's, else none (the texture as it is).
    const given = (opts.colors || []).map(hexColor);
    const pet = given.some(Boolean) ? null : await petColors(packs, out.id);
    out.colorSource = given.some(Boolean) ? 'options' : pet ? 'pet' : 'none';
    // A monster's body colors come from the server (its Extra colors); with none, mid grey.
    const body = [0, 1, 2].map((i) => given[i] || (pet && pet[i]) || '#808080');
    out.dyes = body.map((rgb, i) => ({ slot: i + 1, color: null, rgb, presets: [] }));
    const sc = script.face.sc != null ? palette.get(+script.face.sc) : null;
    out.skin = hexColor(opts.skin) || sc || (humanoid ? FIXED.skin : '#808080');
    out.skinSource = hexColor(opts.skin) ? 'options' : sc ? 'setface' : humanoid ? 'default' : 'none';
    out.hair = FIXED.hair;

    // A model file's parts on this skeleton; with opts.cache read once a session (the parts are only
    // read from afterwards: each character copies what it changes), their textures noted in out.
    const partsOf = async (path) => {
      if (!opts.cache) return convertMesh(packs, path, skel, out, true);
      const kept = await packs.once('racemesh:' + out.framework + ':' + path, async () => {
        const own = { textures: {}, texinfo: {}, bases, mats };
        const mesh = await convertMesh(packs, path, skel, own, true);
        return mesh && { mesh, textures: own.textures, texinfo: own.texinfo };
      });
      if (!kept) return null;
      Object.assign(out.textures, kept.textures);
      Object.assign(out.texinfo, kept.texinfo);
      return kept.mesh;
    };
    const addParts = async (path, group) => {
      const mesh = await partsOf(path);
      if (!mesh) return 0;
      out.hidden += mesh.hidden;
      for (const m of mesh.meshes) {
        const bi = boneIndex.has(m.boneKey) ? boneIndex.get(m.boneKey) : -1;
        out.parts.push({ ...m, group, file: path, boneIndex: bi, parentIndex: bi >= 0 ? out.bones[bi].parent : -1, visible: true });
      }
      return mesh.meshes.length;
    };
    out.groups.push({ kind: 'race', label: 'Body', mesh: meshName, file: meshPath, colors: body });
    if (meshPath) await addParts(meshPath, 0);

    // What it wears. A face item from setface ft, or the default face for human skeletons; then
    // opts.equipment.
    const items = script.items.slice();
    if (/^\d+$/.test(script.face.ft || '')) items.unshift({ id: script.face.ft, pocket: 3, colors: [null, null, null] });
    else if (!replacing && humanoid && !/giant/i.test(row.Framework)) items.unshift({ id: /female/i.test(row.Framework) ? '3900' : '4900', pocket: 3, colors: [null, null, null] });
    items.push(...(opts.equipment || []));
    const fields = itemFieldsFor(row.Framework || '', row.Gender);
    const seen = new Set();
    const gearShows = row.EquipmentVisible !== 'false';
    for (const it of items) {
      if (seen.has(it.pocket)) continue;
      if (!gearShows && !(it.pocket === 5 && !meshPath)) continue;
      const irow = await itemRow(packs, it.id);
      if (!irow) continue;
      let mesh = '', field = '';
      for (const f of fields) { mesh = (irow[f] || '').trim(); if (mesh) { field = f; break; } }
      if (mesh.startsWith(';')) mesh = mesh.slice(1).split('<')[0];
      const folder = field === 'File_FemaleGiantMesh' ? '/giant/female/' : field === 'File_GiantMesh' ? '/giant/' : /female/.test(field.toLowerCase()) ? '/female/' : '/male/';
      const path = mesh && findPmg(bases, mesh, { folder });
      if (!path) continue;
      const defaults = [];
      for (let i = 0; i < 3; i++) defaults.push(it.colors[i] || (await dyeOf(packs, i + 1, irow['App_Color' + (i + 1)])).rgb || '#ffffff');
      const group = out.groups.length;
      out.groups.push({ kind: 'item', id: it.id, pocket: it.pocket, label: POCKETS[it.pocket], name: irow.Text_Name1 || irow.Text_Name0 || '',
        mesh, file: path, colors: defaults, anim: (/^\s*(tool_[\w]+)/i.exec(irow.App_AnimationType || '') || [])[1] || '',
        wearType: irow.App_WearType || '', xml: irow.XML || '', attrType: irow.Attr_Type || '', category: irow.Category || '' });
      if (await addParts(path, group)) seen.add(it.pocket);
      if (it.pocket === 4) out.hair = defaults[0];
    }
    // Body proportions. Only the three giant races take the giant formula; a male giant's depends on
    // a game setting that isn't known here, so male giants keep their shape. The per-joint factors
    // (head, chest, body, arms, legs, hands, feet) are the player body's: only races on the four
    // player skeletons (HUMAN_SKELETON) take them; any other race, and p.uniform (a monster's size),
    // takes the height factor alone (as a /beast_scale/ race). The client's per-joint factors (Pleione
    // FUN_63936c7d) skip only /beast_scale/ races, none of which MabiPro has, but which characters reach
    // that function isn't traced (it's a virtual call); applied to other skeletons, Neid's head shrinks
    // to 0.81 of its jaw's length (the jaw juts past the snout), a Giant White Wolf's to about 0.6, and
    // a bookcase NPC (fatness 0) squashes, which the game doesn't show.
    const p = opts.proportions, giant = +out.id >= 8000 && +out.id <= 8002;
    if (p && ['height', 'fatness', 'upper', 'lower'].every((k) => p[k] != null && Number.isFinite(+p[k])) && (!giant || row.Gender === '1')) {
      const whole = !!p.uniform || !HUMAN_SKELETON.test(row.Framework || '') || (row.RaceDesc || '').toLowerCase().includes('/beast_scale/');
      out.bodyShape = bodyShape({ height: +p.height, fatness: +p.fatness, upper: +p.upper, lower: +p.lower },
        { giant, female: row.Gender === '1', beast: whole });
    }
    if (opts.face) out.face = opts.face;
    raceVisibility(out);
    linkSeams(out);
    delete out.bases; delete out.mats;
    return out;
  }

  // --- Which parts show: the client's linking rules ---------------------------------------
  // The head's states by the hat's App_WearType (two digits; no hat is 01): [hat, face, hair], ''
  // for none (row 05: no hair under the hat). Rows 53-55 have a second form (y2) for a hat flag
  // that isn't known here.
  const HEAD_ROWS = { '01': ['x1', 'f1', 'h1'], '02': ['x1', 'f1', 'h2'], '03': ['x1', 'f2', 'h3'], '04': ['x1', 'f3', 'h4'],
    '05': ['x1', 'f4', ''], '06': ['x1', 'f1', 'h6'], '07': ['x1', 'f2', ''], '08': ['x1', 'f1', ''],
    '53': ['y1', 'f2', 'h3'], '54': ['y1', 'f3', 'h4'], '55': ['y1', 'f4', ''] };
  const headStates = (wearType) => (HEAD_ROWS[String(parseInt(wearType, 10) || 1).padStart(2, '0')] || HEAD_ROWS['01']).filter(Boolean);
  // A group's shown parts (CMeshGroup::GetMeshGroupStateIndex, per state): for each of its states
  // and '', the first subgroup with that state and the group's size. Parts the header didn't place
  // (sub -1) show when their state is one of them. Returns a flag per part.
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
  // Pockets' priority when two shown parts sit on the same bone and slot (Pleione.dll!FUN_638e622b):
  // Default=0, Clothes/Robe=1, Head/Gloves/Shoes=2, Face/Hair/Weapons/Shields=3.
  const PRIORITY = { 5: 1, 9: 1, 8: 2, 6: 2, 7: 2, 3: 3, 4: 3, 10: 3, 12: 3 };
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
  // The size letter gloves (0) and shoes (1) take (Pleione.dll!FUN_638e6976 & FUN_638e6a72):
  // full-body robe XML glove_size / shoes_size (else 'l'), else clothes App_WearType letter, else 's'.
  function wornSize(model, which, fullRobe) {
    if (fullRobe) {
      const dec = (fullRobe.xml || '').replace(/&quot;/g, '"');
      const m = new RegExp((which ? 'shoes' : 'glove') + '_size\\s*=\\s*"?([sml])', 'i').exec(dec);
      return m ? m[1].toLowerCase() : 'l';
    }
    const clothes = model.groups.find((g) => g.pocket === 5);
    let t = clothes && (clothes.wearType || '').trim().toLowerCase();
    if (t && /^b[sml]{2}/.test(t)) t = t.slice(1);
    const ch = t && t[which];
    return ch && /^[sml]$/.test(ch) ? ch : 's';
  }

  // The race's shown parts, by the game's rules (Pleione.dll!FUN_638e5a21 & FUN_638e622b):
  function raceVisibility(model) {
    const G = model.groups, giant = /giant/i.test(model.framework || '');
    const holds = { r: G.some((g) => g.pocket === 10), l: G.some((g) => g.pocket === 12) };
    const byGroup = new Map();
    model.parts.forEach((p) => { if (!byGroup.has(p.group)) byGroup.set(p.group, []); byGroup.get(p.group).push(p); });
    const robeIdx = G.findIndex((g) => g.pocket === 9);
    const fullRobe = robeIdx >= 0 && isFullBodyRobe(G[robeIdx], byGroup.get(robeIdx)) ? G[robeIdx] : null;
    const clothesIdx = G.findIndex((g) => g.pocket === 5);
    const hasClothes = clothesIdx >= 0 && hasBodyCoverage(byGroup.get(clothesIdx));
    const hat = G.find((g) => g.pocket === 8);
    const common = [...headStates(hat ? hat.wearType : ''), 'uncover',
      (holds.l || giant ? 'fist' : 'palm') + 'l', (holds.r || giant ? 'fist' : 'palm') + 'r'];
    for (const [gi, parts] of byGroup) {
      const g = G[gi];
      if ((g.kind === 'race' && (hasClothes || fullRobe)) || (g.pocket === 5 && fullRobe)) {
        parts.forEach((p) => { p.visible = false; });
        continue;
      }
      const states = common.concat(g.pocket === 10 ? ['r'] : g.pocket === 12 ? [String(g.attrType) === '7' ? 'lr' : 'r'] : []);
      const isSizedWeapon = (g.pocket === 10 || g.pocket === 12) &&
        parts.some((p) => p.sub >= 0 && (p.key2 === 's' || p.key2 === 'm' || p.key2 === 'l'));
      const size = (g.pocket === 6 || isSizedWeapon) ? wornSize(model, 0, fullRobe) : g.pocket === 7 ? wornSize(model, 1, fullRobe) : '';
      let show = pickSubgroups(parts, states, size);
      // A group none of whose subgroups match (a monster body made only of alternatives): its first.
      if (!show.some(Boolean)) {
        const first = Math.min(...parts.map((p) => (p.sub >= 0 ? p.sub : Infinity)));
        show = parts.map((p) => p.sub === first || (first === Infinity && !p.key1));
      }
      parts.forEach((p, i) => { p.visible = show[i]; });
    }
    const top = new Map();
    model.parts.forEach((p, i) => {
      if (!p.visible) return;
      const g = G[p.group], isBackWing = g.pocket === 9 && !fullRobe;
      const k = p.boneKey + '#' + p.part + (isBackWing ? '#wing' : ''), pr = isBackWing ? 2 : (PRIORITY[g.pocket] || 0), cur = top.get(k);
      if (!cur || pr >= cur.pr) top.set(k, { i, pr });
    });
    const keep = new Set([...top.values()].map((x) => x.i));
    model.parts.forEach((p, i) => { if (p.visible && !keep.has(i)) p.visible = false; });
  }

  // --- Poses ---------------------------------------------------------------------------
  // db/motion.xml maps a race to its animations: <Motion Class Classifier="Wolf/*/*/*"
  // Parent_Class> blocks of <Property Element="StandFriendly01" Value="monster/anim/wolf/..">.
  // The classifier is RaceDesc's first part / gender / right-hand tool / left-hand tool (the items'
  // App_AnimationType, e.g. Tool_A01); a missing element is looked up in Parent_Class. The value is
  // gfx/char/<value>.ani.
  const POSES = [['StandFriendly01', 'Standing'], ['StandOffensive01', 'Battle stance']];

  // { class (lower case): { classifier: [4 parts], parent, props: { element: value } } }; only the
  // POSES elements are kept. motion.xml is ~60 MB, so the index is kept in IndexedDB.
  function motionIndex(packs) {
    return packs.once('motions', async () => {
      if (packs.motions) return new Map(packs.motions); // a hosted copy's, made by the export
      const e = packs.entries.get('db/motion.xml');
      if (!e) return new Map();
      const stamp = 'mot1:' + e.seed + ':' + e.size;
      const saved = await idbGet('motions').catch(() => null);
      if (saved && saved.stamp === stamp) return new Map(saved.list);
      const t = await packs.text('db/motion.xml');
      const out = new Map();
      const want = new RegExp('<Property\\s+Category="\\w*"\\s+Element="(' + POSES.map((p) => p[0]).join('|') + ')"\\s+Value="([^"]*)"', 'g');
      let at = t ? t.indexOf('<Motion ') : -1;
      while (at >= 0) {
        const next = t.indexOf('<Motion ', at + 8);
        const block = t.slice(at, next < 0 ? t.length : next);
        const head = attrs(block.slice(0, block.indexOf('>')));
        const props = {};
        for (const m of block.matchAll(want)) props[m[1]] = m[2];
        if (head.Class) out.set(head.Class.toLowerCase(), { classifier: (head.Classifier || '').toLowerCase().split('/'), parent: (head.Parent_Class || '').toLowerCase(), props });
        at = next;
      }
      idbSet('motions', { stamp, list: [...out] }).catch(() => {});
      return out;
    });
  }

  // The motion class for a race and what it holds (best classifier match), or null.
  function findMotion(index, raceDesc, right, left) {
    const [kind, gender] = (raceDesc || '').toLowerCase().split('/');
    const seg = (c, v) => (c === v ? 2 : c === '*' ? 1 : 0);
    const best = (r, l) => {
      let found = null, score = 0;
      for (const [cls, m] of index) {
        const c = m.classifier;
        if (c[0] !== kind) continue;
        const s = [seg(c[1], gender || 'none') || (c[1] === 'none' || !gender || gender === 'none' ? 1 : 0), seg(c[2], r), seg(c[3], l)];
        if (s.includes(0)) continue;
        const total = s[0] + s[1] * 4 + s[2] * 4;
        if (total > score) { score = total; found = cls; }
      }
      return found;
    };
    return best(right, left) || best(right, 'none') || best('none', 'none');
  }

  function motionProp(index, cls, element) {
    for (let i = 0; cls && i < 32; i++) {
      const m = index.get(cls);
      if (!m) return null;
      if (m.props[element]) return m.props[element];
      cls = m.parent;
    }
    return null;
  }

  // The poses a race can show: [{ element, label, path }] (bind pose not included).
  async function racePoses(packs, model) {
    const index = await motionIndex(packs);
    const tool = (pocket) => ((model.groups.find((g) => g.pocket === pocket) || {}).anim || 'none').toLowerCase();
    const cls = findMotion(index, model.raceDesc, tool(10), tool(12));
    model.motion = cls;
    const out = [];
    for (const [element, label] of POSES) {
      const v = motionProp(index, cls, element);
      const path = v && 'gfx/char/' + v.toLowerCase().replace(/\\/g, '/') + '.ani';
      if (!path || !packs.has(path) || out.some((p) => p.path === path)) continue;
      // Some races' "standing" motion is a knocked-down, dying or dead one (the human soldiers lie
      // flat) or a cutscene's (Cai kneeling): not a pose to show them in.
      if (/natural_down|dying|_dead|_die\b|_death|cutscene/.test(path)) continue;
      if (!fitsSkeleton(model.bones, parseAni(await packs.read(path)))) continue;
      out.push({ element, label, path });
    }
    return out;
  }

  // Whether an animation was made for this skeleton: its first keys' bone offsets against the
  // skeleton's own. The motion class comes from RaceDesc, which some races share with a different
  // skeleton (wagon and joust horses, Krug, the Dark Commanders, the magic carpets): those animations
  // crumple the model, so they aren't offered. Off overall by over 45% of the bone lengths and on
  // most bones (one far-moved bone, as a ghost hiding its spare bodies, isn't enough).
  function fitsSkeleton(bones, tracks) {
    let off = 0, len = 0, bad = 0, n = 0;
    for (let i = 1; i < Math.min(tracks.length, bones.length); i++) {
      const k = tracks[i] && tracks[i][0];
      if (!k) continue;
      const b = bones[i].local, L = Math.hypot(b[3], b[7], b[11]), d = Math.hypot(k.pos[0] - b[3], k.pos[1] - b[7], k.pos[2] - b[11]);
      off += d; len += L; n++;
      if (d > Math.max(1, 0.25 * L)) bad++;
    }
    return !(len && off / len > 0.45 && bad > n / 2);
  }

  // .ani: "pa!\0", u16 version (0x0301), header to 0x3A (frame count, frame time, duration, bone
  // count...), then one track per bone in the skeleton's order (and sometimes one more): a 24-byte
  // head (u32, u16 key count at +4, junk, u32 key bytes at +12, two u32 flags) and 36-byte keys:
  // u32 time (ticks, 4,800 a second: see parseAnimation), f32 position[3] (relative to the parent),
  // f32 (0 or 1, unknown), f32 rotation quaternion x, y, z, w. The first key of each track is at
  // time 0. Only the first keys are used here (a pose); parseAnimation reads the file for playing.
  function parseAni(d) {
    const tracks = [];
    if (!d || d.length < 0x3a || cstr(d, 0, 4) !== 'pa!') return tracks;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    let p = 0x3a;
    while (p + 24 <= d.length) {
      const n = dv.getUint16(p + 4, true);
      if (p + 24 + n * 36 > d.length) break;
      const keys = [];
      for (let i = 0; i < n; i++) {
        const k = p + 24 + 36 * i;
        keys.push({ time: dv.getUint32(k, true), pos: [0, 1, 2].map((j) => dv.getFloat32(k + 4 + 4 * j, true)),
          rot: [0, 1, 2, 3].map((j) => dv.getFloat32(k + 20 + 4 * j, true)) });
      }
      tracks.push(keys);
      p += 24 + n * 36;
    }
    return tracks;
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

  // Per bone: posed world x inverse(bind world), from the first key of each track. A track's
  // rotation is the transpose of the frm's local rotation (checked against the wolf: same
  // translations, transposed axes). When the animation belongs to a bigger skeleton (goblins use
  // the human ones) only its rotations are used, with the race's own bone lengths.
  function poseMatrices(bones, tracks) {
    const own = tracks.length <= bones.length + 1;
    const world = [], out = [];
    bones.forEach((b, i) => {
      const k = tracks[i] && tracks[i][0];
      let local = b.local;
      if (k) {
        let [x, y, z, w] = k.rot;
        const l = Math.hypot(x, y, z, w) || 1;
        x /= -l; y /= -l; z /= -l; w /= l; // the conjugate: the transposed rotation
        const t = own ? k.pos : [b.local[3], b.local[7], b.local[11]];
        local = new Float64Array([
          1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), t[0],
          2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), t[1],
          2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), t[2],
          0, 0, 0, 1]);
      }
      world[i] = b.parent >= 0 && world[b.parent] ? mul4(world[b.parent], local) : local;
      out[i] = mul4(world[i], invert4(b.world));
    });
    return out;
  }

  // Welding, as the client does it (CFramework::UpdateNewMeshLinkage, then _Transform each frame):
  // parts move rigidly with their bones; then the copies of a vertex that sat within WELD of each
  // other in the bind pose, in different parts (anywhere on the model: body and everything worn),
  // chained through shared copies, all take their weights' mean position, and the smooth copies
  // their weighted normal. Only welding entries of group 0 take part; a vertex with no partner
  // stays rigid. model.welds: [[part index, vertex, weight, smooth], ...] per group of copies.
  const WELD = 0.2;
  function linkSeams(model) { model.welds = weldSets(model.parts); }
  // The weld sets of parts (visible ones, on a bone): [[part index, vertex, weight, smooth], ...] per
  // set of 2 or more copies.
  function weldSets(parts) {
    const cell = (v) => Math.floor(v / WELD), grid = new Map(), ids = [];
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
    return [...sets.values()].filter((s) => s.length > 1);
  }

  // A part's vertices in a pose, rigid on its bone (mats null: the bind pose as it is).
  function posePart(part, mats) {
    if (!mats) return { pos: part.pos.slice(), nrm: part.nrm.slice() };
    const n = part.verts, pos = new Float32Array(n * 3), nrm = new Float32Array(n * 3);
    const X = part.boneIndex >= 0 && mats[part.boneIndex] || IDENTITY;
    for (let i = 0; i < n; i++) {
      const x = part.pos[i * 3], y = part.pos[i * 3 + 1], z = part.pos[i * 3 + 2];
      pos[i * 3] = X[0] * x + X[1] * y + X[2] * z + X[3];
      pos[i * 3 + 1] = X[4] * x + X[5] * y + X[6] * z + X[7];
      pos[i * 3 + 2] = X[8] * x + X[9] * y + X[10] * z + X[11];
      const nx = part.nrm[i * 3], ny = part.nrm[i * 3 + 1], nz = part.nrm[i * 3 + 2];
      const qx = X[0] * nx + X[1] * ny + X[2] * nz, qy = X[4] * nx + X[5] * ny + X[6] * nz, qz = X[8] * nx + X[9] * ny + X[10] * nz;
      const l = Math.max(1e-6, Math.hypot(qx, qy, qz));
      nrm[i * 3] = qx / l; nrm[i * 3 + 1] = qy / l; nrm[i * 3 + 2] = qz / l;
    }
    return { pos, nrm };
  }

  // Every part posed, then welded: posed[i] = { pos, nrm } for the model's parts (null when hidden).
  function poseModel(model, mats) {
    const posed = model.parts.map((p) => (p.visible && p.tris ? posePart(p, mats) : null));
    for (const set of model.welds || []) {
      let sw = 0;
      for (const c of set) if (posed[c[0]]) sw += c[2] > 0 ? c[2] : 0;
      const even = sw <= 0;
      const P = [0, 0, 0], N = [0, 0, 0];
      let total = 0;
      for (const [pi, i, w0, smooth] of set) {
        const q = posed[pi];
        if (!q) continue;
        const w = even ? 1 : Math.max(0, w0);
        total += w;
        for (let k = 0; k < 3; k++) { P[k] += w * q.pos[i * 3 + k]; if (smooth) N[k] += w * q.nrm[i * 3 + k]; }
      }
      if (!total) continue;
      const l = Math.hypot(N[0], N[1], N[2]);
      for (const [pi, i, , smooth] of set) {
        const q = posed[pi];
        if (!q) continue;
        for (let k = 0; k < 3; k++) q.pos[i * 3 + k] = P[k] / total;
        if (smooth && l > 1e-6) for (let k = 0; k < 3; k++) q.nrm[i * 3 + k] = N[k] / l;
      }
    }
    return posed;
  }

  // A pose's bone matrices (null for the bind pose or an unreadable file).
  async function loadPose(packs, model, pose) {
    if (!pose || !pose.path) return null;
    return packs.once('pose:' + model.framework + ':' + pose.path, async () => {
      const tracks = parseAni(await packs.read(pose.path));
      return tracks.length ? poseMatrices(model.bones, tracks) : null;
    });
  }

  // ======================================================================================
  // Creatures (makeCreature, below): how the client dresses, skins and animates a character
  // ======================================================================================
  // The pure half (no three.js; the Node test runs it): body proportions, the face, the seams as GPU
  // skinning, the client's animator playing one clip, and which idle a race plays. Each rule names
  // the client function it follows.

  // --- Body proportions ---
  // A look's height, fatness, upper and lower body (npc.xml's <scale>; 1 is the norm) as the client
  // applies them (Pleione FUN_63936c7d, Standard ICharacter::GetScaleHeightBaseFactor): the whole
  // model is scaled by the height factor, 0.4 h + 0.6 (giants 0.16 h + 0.84, and 0.032 more for male
  // giants under a game setting that isn't known here), outside the skeleton, so the animation's
  // offsets scale too; the head, chest, body, arms, legs, hands and feet thicken by factors of their
  // own. Beasts (RaceDesc with /beast_scale/) take the height factor alone. o: { giant, female,
  // maleGiantRenewal, beast }. { height, scales: Map(bone key -> factor) }.
  function bodyShape(p, o) {
    o = o || {};
    const height = o.giant ? p.height * 0.16 + 0.84 + (o.maleGiantRenewal && !o.female ? 0.032 : 0) : p.height * 0.4 + 0.6;
    if (o.beast) return { height: Math.max(0.01, height), scales: new Map() };
    let head, hand, foot;
    if (height < 1) { head = 1 / (height * 0.9 + 0.1); hand = foot = 2 - height; }
    else if (height < 2) { head = 1.2 / (height + 0.2); hand = height * 0.2 + 0.75; foot = height * 0.1 + 0.9; }
    else if (height < 2.5) { head = ((height - 2) * 2 + 1.2) / 2.2; hand = 1.15 - (height - 2) * 0.3; foot = 1.1 - (height - 2) * 0.2; }
    else head = hand = foot = 1;
    const fat = p.fatness <= 1 ? p.fatness * 0.5 + 0.5 : p.fatness;
    const upperEnd = p.upper <= 1 ? p.upper * 0.25 + 0.75 : p.upper * 0.5 + 0.5;
    const upper = p.upper <= 1 ? p.upper * 0.5 + 0.5 : p.upper;
    const lowerEnd = p.lower <= 1 ? p.lower * 0.25 + 0.75 : p.lower * 0.5 + 0.5;
    const lower = p.lower <= 1 ? p.lower * 0.5 + 0.5 : p.lower;
    const scales = new Map([['head', head], ['chest', Math.max(upperEnd, (p.fatness - 1) * 0.35 + 1)],
      ['body', Math.max(lowerEnd, (p.fatness - 1) * 0.45 + 1)]]);
    for (const side of ['l', 'r']) {
      scales.set('arm1' + side, Math.max(fat, upper)); scales.set('arm2' + side, Math.max(fat, upperEnd));
      scales.set('leg1' + side, Math.max(fat, lower)); scales.set('leg2' + side, Math.max(fat, lowerEnd));
      scales.set('hand' + side, hand); scales.set('foot' + side, foot);
    }
    return { height, scales };
  }

  // A part's scale on its bone (Renderer2 FUN_100d15d4): x and z take the bone's factor; y only on a
  // bone no other bone hangs from (FUN_100ae375 sets the flag, FUN_10128706 clears it on every
  // parent). Bones match by their exact key (GetJointIndex), not boneKey's looser match.
  function bodyPartScale(bones, index, shape) {
    const bone = bones[index], f = bone ? shape.scales.get(bone.key) ?? 1 : 1;
    return [f, bones.some((b) => b.parent === index) ? 1 : f, f];
  }

  // A part scaled about its own pivot (CTransformer::SetScale: about inverse(minor) x origin, then
  // placed: BoneWorld x minor x the pivot's scale), from its file's vertices (convertMesh's raw,
  // rawNrm). The normals take the same 3x3 and keep their lengths until the seams are welded (a smooth
  // seam weighs each copy's normal as it is: CRC_Mesh::_Transform). A copy with matrix, pos and nrm
  // replaced; the part itself when every factor is 1.
  function scaleBodyPart(part, scale) {
    if (scale.every((v) => v === 1)) return part;
    const inverse = invert4(part.minor), pivot = Float64Array.from(IDENTITY);
    for (let a = 0; a < 3; a++) { pivot[a * 5] = scale[a]; pivot[a * 4 + 3] = (1 - scale[a]) * inverse[a * 4 + 3]; }
    const X = mul4(part.matrix, pivot), n = part.verts, src = part.raw, srcN = part.rawNrm;
    const pos = new Float32Array(n * 3), nrm = new Float32Array(n * 3);
    for (let v = 0; v < n; v++) {
      const at = v * 3;
      for (let a = 0; a < 3; a++) {
        const r = a * 4;
        pos[at + a] = X[r] * src[at] + X[r + 1] * src[at + 1] + X[r + 2] * src[at + 2] + X[r + 3];
        nrm[at + a] = X[r] * srcN[at] + X[r + 1] * srcN[at + 1] + X[r + 2] * srcN[at + 2];
      }
    }
    return { ...part, matrix: X, pos, nrm };
  }

  // --- The face ---
  // db/faceemotion2.xml (Standard CEmotionMgr::LoadXML): per eye style (<EyeEmotionList>) and mouth
  // style (<MouthEmotionList>), <Emotion ID FaceId integer1..integer60> rows: for the face items
  // FaceId allows (ids and first~last ranges; none: every face), the frame of the face texture's eye
  // or mouth grid that each of the 60 expressions shows. { eyes, mouths: Map(style -> [{ faces:
  // [[first, last]], frames: [60 frames] }]) }.
  function parseFaceEmotions(text) {
    const read = (section) => {
      const out = new Map();
      const body = (new RegExp('<' + section + '\\b[^>]*>([\\s\\S]*?)</' + section + '>').exec(text || '') || [])[1] || '';
      for (const m of body.matchAll(/<Emotion\b[^>]*>/g)) {
        const a = {};
        for (const kv of m[0].matchAll(/(\w+)\s*=\s*"([^"]*)"/g)) a[kv[1]] = kv[2];
        const id = parseInt(a.ID, 10);
        if (!Number.isFinite(id)) continue;
        // FaceId (Standard FUN_100441f7): ids other than 0, and ranges first~last going up.
        const faces = [];
        for (const t of (a.FaceId || '').split(/[,\s]+/)) {
          if (/^-?\d+$/.test(t)) { if (+t !== 0) faces.push([+t, +t]); continue; }
          const r = /^(\d+)~(\d+)$/.exec(t);
          if (r && +r[1] > 0 && +r[1] < +r[2]) faces.push([+r[1], +r[2]]);
        }
        if (!out.has(id)) out.set(id, []);
        out.get(id).push({ faces, frames: Array.from({ length: 60 }, (_, i) => parseInt(a['integer' + (i + 1)], 10) || 0) });
      }
      return out;
    };
    return { eyes: read('EyeEmotionList'), mouths: read('MouthEmotionList') };
  }

  // The frame a style shows for an expression (0, the neutral one a character starts with: Pleione
  // FUN_638ed0cb) on a face item (faceClass): the first of the style's rows that allows the face
  // (face 0 skips the check: FUN_638ece35). -1 when there is none.
  function emotionFrame(table, style, faceClass, expression) {
    expression = expression || 0;
    if (!Number.isInteger(expression) || expression < 0 || expression >= 60) return -1;
    const v = (table.get(style) || []).find((r) => faceClass === 0 || !r.faces.length || r.faces.some(([a, b]) => faceClass >= a && faceClass <= b));
    return v ? v.frames[expression] : -1;
  }

  // Where a frame sits in the face texture, as a shift of the part's UVs (Renderer2 FUN_100ad67f,
  // tas_slidegrid::GetMappingInUV): mouths in cells 1/8 wide and 1/16 high, 8 across; eyes in cells
  // 1/16 wide and 1/32 high, frames 0-127 four across, later ones twelve across from the fifth
  // column. null for no frame.
  function faceOffset(kind, frame) {
    if (!Number.isInteger(frame) || frame < 0) return null;
    if (kind === 'mouth') return [(frame % 8) / 8, Math.floor(frame / 8) / 16];
    return frame < 128 ? [(frame % 4) / 16, Math.floor(frame / 4) / 32] : [(4 + (frame - 128) % 12) / 16, Math.floor((frame - 128) / 12) / 32];
  }

  // A look's face as the client shows it (Pleione FUN_638ece35): face { item (the face item; 0 or
  // none: any face), eyeType, eyeColor, mouthType }, as npc.xml's <face> writes them (eyeColor a
  // db/color.xml palette number). { eyeColor: '#rrggbb' | null (the color parts with color map 'e'
  // take: FUN_63935ce9), eyeOffset, mouthOffset (faceOffset) }.
  async function faceLook(packs, face) {
    const palette = await sysPalette(packs);
    const emotions = await packs.once('faceemotions', async () => parseFaceEmotions(await packs.text('db/faceemotion2.xml')));
    const faceClass = parseInt(face.item != null ? face.item : face.id, 10) || 0;
    return { eyeColor: palette.get(+face.eyeColor) ?? null,
      eyeOffset: faceOffset('eyes', emotionFrame(emotions.eyes, +face.eyeType, faceClass)),
      mouthOffset: faceOffset('mouth', emotionFrame(emotions.mouths, +face.mouthType, faceClass)) };
  }

  // A head part's UVs moved to the look's eye frame (part slot 6) or mouth frame (slot 7); any other
  // part's as they are. A copy when moved (a part's own UVs are shared by every look).
  function faceUv(part, face) {
    if (!face || (part.joint || '').toLowerCase() !== 'head') return part.uv;
    const o = part.part === 6 ? face.eyeOffset : part.part === 7 ? face.mouthOffset : null;
    if (!o || (o[0] === 0 && o[1] === 0)) return part.uv;
    const uv = part.uv.slice();
    for (let i = 0; i < uv.length; i += 2) { uv[i] += o[0]; uv[i + 1] += o[1]; }
    return uv;
  }

  // A part's color as the client sets it (CRC_Mesh::ColorOverride's color names, as applyDyes):
  // 'e' the eyes' (faceLook), skin the skin's, hair the hair item's color 1, a digit 1-3 the body's
  // colors on the race's own parts and the item's on worn ones, anything else white. '#rrggbb'.
  function partDye(model, p) {
    const slot = slotOf(p.colormap);
    if ((p.colormap || '').toLowerCase() === 'e') return (model.face && model.face.eyeColor) || FIXED[0];
    if (slot === 'skin') return model.skin;
    if (slot === 'hair') return model.hair;
    if (typeof slot === 'number' && slot > 0) return (p.group === 0 ? model.dyes.map((d) => d.rgb) : model.groups[p.group].colors)[slot - 1] || FIXED[0];
    return FIXED[0];
  }

  // --- The seams as GPU skinning ---
  // The client moves each part rigidly with its bone and then welds its seams (weldSets, poseModel).
  // On the GPU that is plain skinning with up to 4 influences a vertex:
  // - a vertex on no seam: its part's bone, weight 1, at its bind position;
  // - a welded copy: every copy of its set takes the same influences (one per bone in the set, its
  //   weight that bone's share of the set's weights) and the same bind position, the set's weighted
  //   mean v. The copies on bone b sit on average at v_b, not v, so b's influence is a "seam bone": b's
  //   matrix times a move by v_b - v, which gives the sum of share_b x M_b x v_b, the weld's own place;
  // - normals: a smooth copy takes the weighted mean of its set's smooth bind normals, then the
  //   blended rotation; a non-smooth copy keeps its own normal under the blended rotation (the client
  //   keeps it on its own bone: a difference in shading only, on the seam).
  // parts: the model's parts (visible flags set); weldSource: the same parts before body proportions:
  // the client finds its seams before scaling (CFramework::UpdateNewMeshLinkage uses
  // TransformCriterionWithoutScale), so scaled pieces keep their seams. { bones: [{ bone (-1: the
  // identity), offset ([x, y, z] or null: a seam bone's move) }] (the skeleton's bones, then the
  // identity, then the seam bones), parts: [{ partIndex, position, normal, skinIndex (4 a vertex,
  // into bones), skinWeight }] (the drawn parts), welds, overfull (sets of more than 4 bones, kept
  // to their 4 heaviest) }.
  const INFLUENCES = 4, SEAM_EPSILON = 1e-6;
  function bindSkin(parts, boneCount, weldSource) {
    const bones = [];
    for (let i = 0; i < boneCount; i++) bones.push({ bone: i, offset: null });
    const identity = bones.length;
    bones.push({ bone: -1, offset: null });
    const out = new Map();
    parts.forEach((p, pi) => {
      if (!p.visible || !p.idx.length) return;
      const n = p.verts, skinIndex = new Uint16Array(n * INFLUENCES), skinWeight = new Float32Array(n * INFLUENCES);
      const own = p.boneIndex >= 0 ? p.boneIndex : identity;
      for (let i = 0; i < n; i++) { skinIndex[i * INFLUENCES] = own; skinWeight[i * INFLUENCES] = 1; }
      out.set(pi, { partIndex: pi, position: p.pos.slice(), normal: p.nrm.slice(), skinIndex, skinWeight });
    });
    let welds = 0, overfull = 0;
    for (const set of weldSets(weldSource || parts)) {
      // As poseModel: drawn copies only; weights below 0 count as 0, or all 1 when none is above.
      const copies = set.filter((c) => out.has(c[0]));
      if (!copies.length) continue;
      const even = copies.reduce((s, c) => s + (c[2] > 0 ? c[2] : 0), 0) <= 0;
      const weightOf = (c) => (even ? 1 : Math.max(0, c[2]));
      const total = copies.reduce((s, c) => s + weightOf(c), 0);
      if (!total) continue;
      welds++;
      // Per bone: its share of the weights and its copies' weighted mean bind position.
      const perBone = new Map(), mean = [0, 0, 0], normal = [0, 0, 0];
      for (const c of copies) {
        const p = parts[c[0]], w = weightOf(c);
        let e = perBone.get(p.boneIndex);
        if (!e) perBone.set(p.boneIndex, e = { w: 0, p: [0, 0, 0] });
        e.w += w;
        for (let k = 0; k < 3; k++) {
          e.p[k] += w * p.pos[c[1] * 3 + k];
          mean[k] += w * p.pos[c[1] * 3 + k];
          if (c[3]) normal[k] += w * p.nrm[c[1] * 3 + k];
        }
      }
      for (let k = 0; k < 3; k++) mean[k] /= total;
      let influences = [...perBone].filter(([, e]) => e.w > 0);
      if (influences.length > INFLUENCES) {
        overfull++;
        influences = influences.sort((a, b) => b[1].w - a[1].w).slice(0, INFLUENCES);
      }
      const kept = influences.reduce((s, [, e]) => s + e.w, 0);
      const slots = influences.map(([bone, e]) => {
        const offset = [e.p[0] / e.w - mean[0], e.p[1] / e.w - mean[1], e.p[2] / e.w - mean[2]];
        const index = bone < 0 ? identity : bone;
        if (bone < 0 || Math.hypot(...offset) < SEAM_EPSILON) return { index, w: e.w / kept };
        bones.push({ bone, offset });
        return { index: bones.length - 1, w: e.w / kept };
      });
      const nl = Math.hypot(...normal);
      for (const c of copies) {
        const s = out.get(c[0]), v = c[1];
        for (let k = 0; k < 3; k++) s.position[v * 3 + k] = mean[k];
        if (c[3] && nl > 1e-6) for (let k = 0; k < 3; k++) s.normal[v * 3 + k] = normal[k] / nl;
        for (let k = 0; k < INFLUENCES; k++) {
          s.skinIndex[v * INFLUENCES + k] = slots[k] ? slots[k].index : 0;
          s.skinWeight[v * INFLUENCES + k] = slots[k] ? slots[k].w : 0;
        }
      }
    }
    return { bones, parts: [...out.values()], welds, overfull };
  }

  // Per bone: posed world x inverse(bind world), from the bones' local matrices (CTransformer::Calc
  // multiplies parent x local). locals: one row-major matrix a bone, or one Float64Array of 16 a bone.
  function boneMatrices(bones, locals) {
    const flat = typeof locals[0] === 'number', at = (i) => (flat ? locals.subarray(i * 16, i * 16 + 16) : locals[i]), world = [];
    return bones.map((b, i) => {
      const parent = b.parent >= 0 ? world[b.parent] : undefined;
      world[i] = parent ? mul4(parent, at(i)) : at(i);
      return mul4(world[i], invert4(b.world));
    });
  }

  // Each skin bone's matrix from the skeleton's bone matrices (mats; null: the bind pose): a seam
  // bone is its bone's matrix times its move.
  function skinMatrices(skin, mats) {
    return skin.bones.map((s) => {
      const M = s.bone >= 0 && mats ? mats[s.bone] || IDENTITY : IDENTITY;
      if (!s.offset) return M;
      const o = Float64Array.from(M), [x, y, z] = s.offset;
      o[3] = M[0] * x + M[1] * y + M[2] * z + M[3];
      o[7] = M[4] * x + M[5] * y + M[6] * z + M[7];
      o[11] = M[8] * x + M[9] * y + M[10] * z + M[11];
      return o;
    });
  }

  // The skinned vertices on the CPU, as the GPU computes them (the sum of weight x skin matrix x bind
  // position): { position, normal } per drawn part.
  function skinPositions(skin, matrices) {
    return skin.parts.map((s) => {
      const n = s.position.length / 3, position = new Float32Array(n * 3), normal = new Float32Array(n * 3), M = new Float64Array(12);
      for (let v = 0; v < n; v++) {
        M.fill(0);
        for (let k = 0; k < INFLUENCES; k++) {
          const w = s.skinWeight[v * INFLUENCES + k];
          if (!w) continue;
          const S = matrices[s.skinIndex[v * INFLUENCES + k]];
          for (let e = 0; e < 12; e++) M[e] += w * S[e];
        }
        const x = s.position[v * 3], y = s.position[v * 3 + 1], z = s.position[v * 3 + 2];
        position[v * 3] = M[0] * x + M[1] * y + M[2] * z + M[3];
        position[v * 3 + 1] = M[4] * x + M[5] * y + M[6] * z + M[7];
        position[v * 3 + 2] = M[8] * x + M[9] * y + M[10] * z + M[11];
        const nx = s.normal[v * 3], ny = s.normal[v * 3 + 1], nz = s.normal[v * 3 + 2];
        const qx = M[0] * nx + M[1] * ny + M[2] * nz, qy = M[4] * nx + M[5] * ny + M[6] * nz, qz = M[8] * nx + M[9] * ny + M[10] * nz;
        const l = Math.max(1e-6, Math.hypot(qx, qy, qz));
        normal[v * 3] = qx / l; normal[v * 3 + 1] = qy / l; normal[v * 3 + 2] = qz / l;
      }
      return { position, normal };
    });
  }

  // --- Animations ---
  // .ani for playing (pleione::CAnimation::Read, CJointAnimation::Read, CAnimationTrack::Read): +0x06
  // u16 start frame, +0x08 u16 end frame, +0x0A u16 frames a second, +0x0C u16 ticks a frame, +0x0E
  // u32 ticks a second (4,800 in all but one file), +0x12 u16 joint (bone track) count, +0x16 f32[4]
  // initial position, +0x26 u32 has movement (one more track follows the joints': the root's travel,
  // the same as the .mov beside it), +0x2A f32[4] movement a loop; from +0x3A the tracks: a 24-byte
  // head (+0 u32 movement pivot, +4 u16 key count, +8 u32 ticks a loop, +12 u32 key bytes, +16 u32
  // position keys valid, +20 u32 rotation keys valid) and parseAni's 36-byte keys. { header, tracks:
  // [{ ticksPerLoop, positionValid, rotationValid, times, positions, rotations }] }, or null.
  function parseAnimation(d) {
    if (!d || d.length < 0x3a || cstr(d, 0, 4) !== 'pa!') return null;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const f32s = (at, n) => Array.from({ length: n }, (_, i) => dv.getFloat32(at + 4 * i, true));
    const header = { version: dv.getUint16(4, true), startFrame: dv.getUint16(6, true), endFrame: dv.getUint16(8, true),
      framesPerSecond: dv.getUint16(10, true), ticksPerFrame: dv.getUint16(12, true), ticksPerSecond: dv.getUint32(14, true),
      jointCount: dv.getUint16(18, true), initialPosition: f32s(22, 4), hasMovement: dv.getUint32(38, true) !== 0, movementPerLoop: f32s(42, 4) };
    const tracks = [];
    // Tracks run to the end of the file (a few worm files have a spare byte after the last).
    for (let p = 0x3a; p + 24 <= d.length;) {
      const n = dv.getUint16(p + 4, true);
      if (p + 24 + n * 36 > d.length) break;
      const times = new Uint32Array(n), positions = new Float32Array(n * 3), rotations = new Float32Array(n * 4);
      for (let i = 0; i < n; i++) {
        const k = p + 24 + 36 * i;
        times[i] = dv.getUint32(k, true);
        for (let j = 0; j < 3; j++) positions[i * 3 + j] = dv.getFloat32(k + 4 + 4 * j, true);
        for (let j = 0; j < 4; j++) rotations[i * 4 + j] = dv.getFloat32(k + 20 + 4 * j, true);
      }
      tracks.push({ movementPivot: dv.getUint32(p, true) !== 0, ticksPerLoop: dv.getUint32(p + 8, true),
        positionValid: dv.getUint32(p + 16, true) !== 0, rotationValid: dv.getUint32(p + 20, true) !== 0, times, positions, rotations });
      p += 24 + n * 36;
    }
    return { header, tracks };
  }

  // The client's x87 runs at single precision (the D3D9 device is made without FPU_PRESERVE): every
  // step of the animator rounds to float (fr). A frame record: position x, y, z, rotation x, y, z, w.
  const fr = Math.fround, MILLITICKS = 4800, SLERP_EPSILON = 1.1920929e-7, STRIDE = 7;
  const u32f = (v) => fr(v >>> 0);

  // D3DXQuaternionSlerp (its x87 code), every step rounded to float: the shorter way round, plain
  // lerp when the two are nearly equal.
  function slerpInto(out, at, a, ai, b, bi, t) {
    const x1 = a[ai], y1 = a[ai + 1], z1 = a[ai + 2], w1 = a[ai + 3], x2 = b[bi], y2 = b[bi + 1], z2 = b[bi + 2], w2 = b[bi + 3];
    const tt = fr(t), one = fr(1 - tt);
    const dot = fr(fr(fr(fr(x1 * x2) + fr(z2 * z1)) + fr(y2 * y1)) + fr(w2 * w1));
    const sign = dot < 0 ? -1 : 1, c = fr(sign * dot);
    let s1, s2;
    if (fr(1 - c) > SLERP_EPSILON) {
      const s = fr(Math.sqrt(fr(1 - fr(c * c)))), theta = fr(Math.atan2(s, c)), inv = fr(1 / s);
      s1 = fr(fr(Math.sin(fr(theta * one))) * inv);
      s2 = fr(fr(Math.sin(fr(theta * tt))) * inv);
    } else { s1 = one; s2 = tt; }
    s2 = fr(s2 * sign);
    out[at] = fr(fr(s1 * x1) + fr(s2 * x2));
    out[at + 1] = fr(fr(s1 * y1) + fr(s2 * y2));
    out[at + 2] = fr(fr(s1 * z1) + fr(s2 * z2));
    out[at + 3] = fr(fr(s1 * w1) + fr(s2 * w2));
  }

  // The last key at or before tick (FindNearestKeyToTick's binary search; 0 before every key).
  function keyBefore(times, tick) {
    let lo = 0, hi = times.length - 1;
    while (lo < hi) { const mid = (lo + hi + 1) >> 1; if (times[mid] <= tick) lo = mid; else hi = mid - 1; }
    return lo;
  }

  // A track at the clock milli (track_iterator::GetKey) into record j of out: the keys either side,
  // the position lerped and the rotation slerped by u = (milli / 1000 - t0) / (t1 - t0); past the last
  // key the last key holds (looping: slerped with itself toward the loop's end, as the code does).
  // The keys' positions are used as they are: GetFrame only records the "valid" flags.
  function sampleKey(out, j, track, milli, loop) {
    const { times, positions: P, rotations: R } = track, n = times.length, k = j * STRIDE;
    const i = keyBefore(times, Math.floor(milli / 1000)), now = fr(u32f(milli) / 1000);
    if (i + 1 < n) {
      const t0 = u32f(times[i]), t1 = u32f(times[i + 1]);
      if (t1 === t0) {
        for (let c = 0; c < 3; c++) out[k + c] = P[i * 3 + c];
        for (let c = 0; c < 4; c++) out[k + 3 + c] = R[i * 4 + c];
        return;
      }
      const u = fr(fr(now - t0) / fr(t1 - t0));
      for (let c = 0; c < 3; c++) out[k + c] = fr(fr(fr(P[(i + 1) * 3 + c] - P[i * 3 + c]) * u) + P[i * 3 + c]);
      slerpInto(out, k + 3, R, i * 4, R, (i + 1) * 4, u);
      return;
    }
    const last = n - 1, loopTicks = track.ticksPerLoop;
    if (loop && milli < loopTicks * 1000 && u32f(loopTicks) !== u32f(times[last])) {
      const t0 = u32f(times[last]), u = fr(fr(now - t0) / fr(u32f(loopTicks) - t0));
      for (let c = 0; c < 3; c++) out[k + c] = fr(fr(fr(P[last * 3 + c] - P[last * 3 + c]) * u) + P[last * 3 + c]);
      slerpInto(out, k + 3, R, last * 4, R, last * 4, u);
      return;
    }
    for (let c = 0; c < 3; c++) out[k + c] = P[last * 3 + c];
    for (let c = 0; c < 4; c++) out[k + 3 + c] = R[last * 4 + c];
  }

  // D3DXMatrixRotationQuaternion (no normalising), rows into the row-major out at m, every step
  // rounded to float. The client's matrices are D3D row-vector ones: stored row-major with the
  // translation in the 4th column, they turn by the quaternion's conjugate (poseMatrices' transpose).
  function quaternionMatrix(out, m, x, y, z, w) {
    const x2 = fr(x + x), y2 = fr(y + y), z2 = fr(z + z);
    const xx = fr(x2 * x), xy = fr(y2 * x), xz = fr(z2 * x), yy = fr(y2 * y), yz = fr(z2 * y), zz = fr(z2 * z);
    const wx = fr(x2 * w), wy = fr(y2 * w), wz = fr(z2 * w);
    out[m] = fr(fr(1 - yy) - zz); out[m + 1] = fr(xy + wz); out[m + 2] = fr(xz - wy);
    out[m + 4] = fr(xy - wz); out[m + 5] = fr(fr(1 - xx) - zz); out[m + 6] = fr(yz + wx);
    out[m + 8] = fr(xz + wy); out[m + 9] = fr(yz - wx); out[m + 10] = fr(fr(1 - xx) - yy);
    out[m + 12] = 0; out[m + 13] = 0; out[m + 14] = 0; out[m + 15] = 1;
  }

  // The client's animator (Renderer2 pleione::CAnimatorContext) playing one clip on its default
  // layer: a creature's idle (PrepareDefaultMotion: SetAnimation(0, 0, idle, loop) on an empty
  // animator plays at once, without a blend). Its clock counts milliticks: each step's whole ms x
  // 4,800 (CPleione::Run passes timeGetTime differences; one tick of a 4,800-a-second file is 1,000),
  // whatever the file's own rate; a looping clip wraps at its loop's end, the rest carried (the
  // layer's iterator, FUN_1012de35). evaluate() samples every joint track (sampleKey), takes the root's
  // travel since the clip's start (its movement track) off the root bones whose positions are valid,
  // so a clip that moves stays in place, and writes each bone's local matrix (quaternionMatrix with the
  // position in the 4th column) into locals: 16 row-major numbers a bone. Bones past the clip's tracks
  // keep their bind local. Nothing is made per frame.
  class ClipAnimator {
    constructor(bones) {
      const n = this.joints = bones.length;
      this.frame = new Float32Array(n * STRIDE);
      for (let j = 0; j < n; j++) this.frame[j * STRIDE + 6] = 1;
      this.move = new Float32Array(STRIDE);
      this.locals = new Float64Array(n * 16);
      this.roots = new Uint8Array(n);
      this.posed = new Uint8Array(n);
      this.bindLocals = bones.map((b) => b.local);
      bones.forEach((b, i) => { this.roots[i] = b.parent < 0 ? 1 : 0; this.locals.set(b.local, i * 16); });
      this.clip = null; this.loop = true; this.milli = 0; this.loopMilli = 0;
    }

    // The clip from its start (CAnimation::BeginAtTime 0). A clip's loop: (end frame - start frame) x
    // ticks a frame (track_iterator_base::GetTicksPerLoop).
    play(clip, loop) {
      const h = clip.header;
      this.clip = clip; this.loop = loop !== false; this.milli = 0;
      this.loopMilli = (h.endFrame - h.startFrame) * h.ticksPerFrame * 1000;
    }

    // One step of ms whole milliseconds. A clip with no length (one frame) that loops never moves; one
    // that doesn't loop stops at its end.
    process(ms) {
      const step = Math.max(0, Math.trunc(ms)) * MILLITICKS, L = this.loopMilli;
      if (!this.clip || !step || (L <= 0 && this.loop)) return;
      const now = this.milli + step;
      this.milli = now < L ? now : this.loop ? now % L : L;
    }

    evaluate() {
      const clip = this.clip;
      if (!clip) return;
      const { header, tracks } = clip, frame = this.frame, locals = this.locals;
      const count = Math.min(header.jointCount, this.joints, tracks.length);
      for (let j = 0; j < count; j++) if (tracks[j].times.length) sampleKey(frame, j, tracks[j], this.milli, this.loop);
      const mv = header.hasMovement ? tracks[header.jointCount] : null;
      if (mv && mv.times.length) {
        sampleKey(this.move, 0, mv, this.milli, this.loop);
        for (let j = 0; j < count; j++) {
          if (!this.roots[j] || !tracks[j].positionValid) continue;
          for (let c = 0; c < 3; c++) frame[j * STRIDE + c] = fr(frame[j * STRIDE + c] - fr(this.move[c] - mv.positions[c]));
        }
      }
      for (let j = 0; j < this.joints; j++) {
        const m = j * 16, k = j * STRIDE;
        if (j >= count) {
          if (this.posed[j]) { locals.set(this.bindLocals[j], m); this.posed[j] = 0; }
          continue;
        }
        this.posed[j] = 1;
        quaternionMatrix(locals, m, frame[k + 3], frame[k + 4], frame[k + 5], frame[k + 6]);
        locals[m + 3] = frame[k]; locals[m + 7] = frame[k + 1]; locals[m + 11] = frame[k + 2];
      }
    }
  }

  // Every bone's skin matrix, posed world x inverse(bind world), from an animator's locals into a bone
  // texture's floats: 16 a bone, column after column (a GLSL mat4 from 4 texels), then the identity
  // at bone bones.length. inverse: the inverse bind worlds, 16 a bone; world: room for 16 a bone.
  function writeBoneMatrices(bones, locals, inverse, world, out) {
    for (let i = 0; i < bones.length; i++) {
      const p = bones[i].parent, m = i * 16;
      if (p >= 0 && p < i) {
        const q = p * 16;
        for (let r = 0; r < 4; r++) for (let c = 0; c < 4; c++) {
          world[m + r * 4 + c] = world[q + r * 4] * locals[m + c] + world[q + r * 4 + 1] * locals[m + 4 + c] +
            world[q + r * 4 + 2] * locals[m + 8 + c] + world[q + r * 4 + 3] * locals[m + 12 + c];
        }
      } else for (let e = 0; e < 16; e++) world[m + e] = locals[m + e];
      for (let r = 0; r < 4; r++) for (let c = 0; c < 4; c++) {
        out[m + c * 4 + r] = world[m + r * 4] * inverse[m + c] + world[m + r * 4 + 1] * inverse[m + 4 + c] +
          world[m + r * 4 + 2] * inverse[m + 8 + c] + world[m + r * 4 + 3] * inverse[m + 12 + c];
      }
    }
    const e = bones.length * 16;
    for (let k = 0; k < 16; k++) out[e + k] = k % 5 ? 0 : 1;
  }

  // --- Which idle ---
  // The client's classifier test (Standard FUN_1002a511 / FUN_1002a819): '*' any run, '?' any one
  // character, compared with case. A '*' before more text takes the FIRST place the text up to the
  // next '*' occurs (no backtracking); after the last '*' the rest must end the string.
  function classifierMatches(pattern, text) {
    let i = 0, j = 0;
    while (i < pattern.length && j < text.length) {
      const c = pattern[i];
      if (c !== '*') {
        if (c !== '?' && c !== text[j]) return false;
        i++; j++;
        continue;
      }
      let next = i + 1;
      while (next < pattern.length && pattern[next] !== '*') next++;
      if (next === pattern.length) {
        const tail = pattern.length - i - 1, at = text.length - tail;
        if (at - j < 0) return false;
        for (let n = 0; n < tail; n++) if (pattern[i + 1 + n] !== text[at + n] && pattern[i + 1 + n] !== '?') return false;
        return true;
      }
      const length = next - i - 1;
      if (length > 0) {
        for (;; j++) {
          let n = 0;
          for (; n < length; n++) {
            if (j + n >= text.length) return false;
            const p = pattern[i + 1 + n];
            if (text[j + n] !== p && p !== '?') break;
          }
          if (n === length) { j += length; break; }
        }
      }
      i = next;
    }
    if (j < text.length) return false;
    while (pattern[i] === '*') i++;
    return i === pattern.length;
  }

  // The motion class the client picks (core::CMotionTable::GetValidMotion): the key is the whole
  // RaceDesc, '/', the right hand's tool, '/', the left hand's ('none' for an empty hand), so
  // 'pethorse/solo/carriage/none/none' for the wagon horse; the classes are tried in their names'
  // order (the table is a map keyed by the lower-case Class) and the first whose Classifier equals the
  // key (ignoring case) or matches it as a pattern wins. With none, findMotion's choice.
  const classOrder = new WeakMap();
  function gameMotionClass(index, raceDesc, right, left) {
    let order = classOrder.get(index);
    if (!order || order.length !== index.size) classOrder.set(index, order = [...index.keys()].sort(cmp));
    const key = (raceDesc || '') + '/' + (right || 'none') + '/' + (left || 'none'), lower = key.toLowerCase();
    for (const name of order) {
      const pattern = index.get(name).classifier.join('/');
      if (pattern.toLowerCase() === lower || classifierMatches(pattern, key)) return name;
    }
    return findMotion(index, raceDesc, right, left);
  }

  // An .ani's pack name from a motion value ('human/male/anim/male_natural_stand_npc_Duncan'; pack
  // names are lower case; an .ani on the end is allowed).
  const motionPath = (v) => 'gfx/char/' + String(v).trim().toLowerCase().replace(/\\/g, '/').replace(/^\/+|\.ani$/g, '') + '.ani';

  // The idle a creature plays: the look's own (motion: as an NPC's script's SetDefaultMotion names
  // it), else its race's StandFriendly01 for what it holds (the friendly stance; which of
  // StandFriendly01-03 the client picks at random isn't followed: 01). The .ani's pack name, or null.
  async function idlePath(packs, model, motion) {
    if (motion && packs.has(motionPath(motion))) return motionPath(motion);
    const index = await motionIndex(packs);
    const tool = (pocket) => ((model.groups.find((g) => g.pocket === pocket) || {}).anim || 'none').toLowerCase();
    const v = motionProp(index, gameMotionClass(index, model.raceDesc, tool(10), tool(12)), 'StandFriendly01');
    return v && packs.has(motionPath(v)) ? motionPath(v) : null;
  }

  // ======================================================================================
  // Props (trees, rocks, herb patches, buildings): shared with region3d.js's walker
  // ======================================================================================

  // db/propdb.xml's classes: class id -> { name (its model's file name), buried, block, event }.
  // event: its ClassPath starts with the Korean for "event": seasonal decorations (Halloween, Christmas lights, festival
  // flags) that stay in the area files all year but only show while their event runs.
  async function propClasses(packs) {
    return packs.once('propclasses', async () => {
      const text = (root.GAME_DATA && root.GAME_DATA.files && root.GAME_DATA.files['db/propdb.xml']) || await packs.text('db/propdb.xml') || '';
      const out = new Map();
      for (const m of text.matchAll(/<PropClass\b([^>]*)>/g)) {
        const a = {};
        for (const k of m[1].matchAll(/(\w+)="([^"]*)"/g)) a[k[1]] = k[2];
        if (a.ClassID) out.set(+a.ClassID, { name: (a.ClassName || '').toLowerCase(), buried: a.IsBuried === 'true', block: a.IsTerrainBlock === 'true', event: /^\/?이벤트/.test(a.ClassPath || '') });
      }
      return out;
    });
  }

  // A prop's skeletons, from its .set (CSettingClass, version 2.2): each state's framework is a .frm
  // ("pf!") right after the class name and the state name (UTF-16). { state: bones (parseFrm) }; each
  // keeps its framework's bytes as data (parseSkeleton reads the bones with their parents from them).
  function setSkeletons(d) {
    const out = {};
    if (!d) return out;
    const u16 = (at) => d[at] | (d[at + 1] << 8);
    for (let at = 0; (at = indexOf(d, PF, at)) >= 0; at += 3) {
      // The state name: the UTF-16 string ending just before (its 0 character at at-2).
      let s = at - 2;
      while (s >= 2 && u16(s - 2)) s -= 2;
      const state = new TextDecoder('utf-16le').decode(d.subarray(s, at - 2)).toLowerCase();
      const bones = parseFrm(d.subarray(at));
      bones.data = d.subarray(at);
      out[state || 'single'] = bones;
    }
    return out;
  }
  const PF = [0x70, 0x66, 0x21, 0x00];

  // A prop's .set mesh-record flags (section 2, read by the game's FUN_100b115b): "set\0", version 2.2,
  // u32 file size, u8 multi-state, u32 state count; per state: u32 2, the state name (UTF-16, 0-ended),
  // u16 record count, 208-byte records (part name char[128] at +4, u32 flag at +0xc8). Returns
  // Map(lower-case part name -> flag) for `state` (multi-state sets) or the first state; the first
  // record of a name wins. Null when the section can't be read.
  function setMeshRecordFlags(d, state) {
    if (!d || d.length < 15 || d[0] !== 0x73 || d[1] !== 0x65 || d[2] !== 0x74 || d[3] !== 0 || d[4] !== 2 || d[5] !== 2) return null;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const multi = d[10] !== 0, count = dv.getUint32(11, true);
    const want = (state || 'single').toLowerCase();
    let at = 15, first = null;
    for (let i = 0; i < count; i++) {
      if (at + 4 > d.length || dv.getUint32(at, true) !== 2) return first;
      at += 4;
      const start = at;
      while (at + 1 < d.length && (d[at] | (d[at + 1] << 8))) at += 2;
      const name = new TextDecoder('utf-16le').decode(d.subarray(start, at)).toLowerCase();
      at += 2;
      if (at + 2 > d.length) return first;
      const n = dv.getUint16(at, true);
      at += 2;
      if (at + n * 208 > d.length) return first;
      const flags = new Map();
      for (let r = 0; r < n; r++, at += 208) {
        const part = cstr(d, at + 4, 128).toLowerCase();
        if (!flags.has(part)) flags.set(part, dv.getUint32(at + 0xc8, true));
      }
      if (!first) first = flags;
      if (multi && name === want) return flags;
    }
    return first;
  }

  // A prop's static parts (convertMesh's statics) for a state, or null when its .set has no mesh-record
  // flags. The game (Renderer2 CSettingClass::CreateInstance) links the state's animation before its
  // mesh group and starts it at time zero; LinkMeshgroup passes each record's `flag == 0`, and the joint
  // attacher files flag-0 meshes as static: transformed once, with their bone's pose at that time
  // (CFramework::_Transform), not every frame. So a flag-0 part sits on its bone's time-zero pose. The
  // framework and animation are setResources', picked by state name as setSkeletons picks skeletons
  // (pickState). Without an animation the bind pose. posed: Map(bone key -> posed world).
  function setStatics(d, state) {
    const flags = setMeshRecordFlags(d, state);
    if (!flags) return null;
    const { frameworks, animations } = setResources(d);
    const bones = parseSkeleton(pickState(frameworks, state)), anim = pickState(animations, state);
    const posed = new Map();
    const pose = anim && bones.length ? poseMatrices(bones, parseAni(anim)) : null;
    bones.forEach((b, i) => posed.set(b.key, pose ? mul4(pose[i], b.world) : b.world));
    return { flags, posed };
  }

  // A .set's embedded resources (Renderer2 FUN_10130390): the u32 at +6 points to a resource count;
  // each resource is u32 type (1000 framework "pf!", 1001 animation "pa!"), u32 byte length, the
  // resource name and the state name (UTF-16, 0-ended), then the payload. { frameworks, animations:
  // { state name (lower case; none: 'single'): payload } }, a later one of a name winning; named:
  // { frameworks, animations: [[resource name (lower case), payload]] } in the file's order.
  function setResources(d) {
    const frameworks = {}, animations = {}, named = { frameworks: [], animations: [] };
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    let at = d.length >= 10 ? dv.getUint32(6, true) : 0;
    const count = at >= 11 && at + 4 <= d.length ? dv.getUint32(at, true) : 0;
    at += 4;
    const str = () => {
      const s = at;
      while (at + 1 < d.length && (d[at] | (d[at + 1] << 8))) at += 2;
      at += 2;
      return new TextDecoder('utf-16le').decode(d.subarray(s, at - 2)).toLowerCase();
    };
    for (let i = 0; i < count && at + 8 <= d.length; i++) {
      const type = dv.getUint32(at, true), length = dv.getUint32(at + 4, true);
      at += 8;
      const name = str(), st = str() || 'single';
      if (at + length > d.length) break;
      const payload = d.subarray(at, at + length);
      at += length;
      if (type === 1000) { frameworks[st] = payload; named.frameworks.push([name, payload]); }
      else if (type === 1001) { animations[st] = payload; named.animations.push([name, payload]); }
      else break;
    }
    return { frameworks, animations, named };
  }

  // db/propstatedb.xml (Standard CPropState::BuildDesc): per <prop name> class, its <statedesc name
  // framework animation meshgroup ... filename> states, names without case, the first of a name
  // winning, the aliases trimmed. Map(class -> Map(state -> { framework, animation, filename })).
  function propStates(packs) {
    return packs.once('propstates', async () => {
      const text = ((await packs.text('db/propstatedb.xml')) || '').replace(/<!--[\s\S]*?-->/g, '');
      const attr = (tag, name) => { const m = new RegExp('\\s' + name + '\\s*=\\s*(?:"([^"]*)"|\'([^\']*)\')').exec(' ' + tag); return m ? decodeEntities(m[1] != null ? m[1] : m[2]) : null; };
      const out = new Map();
      for (const p of text.matchAll(/<prop\b([^>]*)>([\s\S]*?)<\/prop\s*>/g)) {
        const cls = attr(p[1], 'name');
        if (cls == null || out.has(cls.toLowerCase())) continue;
        const states = new Map();
        for (const s of p[2].matchAll(/<statedesc\b([^>]*)>/g)) {
          const name = attr(s[1], 'name');
          if (name == null || states.has(name.toLowerCase())) continue;
          states.set(name.toLowerCase(), { framework: (attr(s[1], 'framework') || '').trim(), animation: (attr(s[1], 'animation') || '').trim(), filename: attr(s[1], 'filename') || '' });
        }
        out.set(cls.toLowerCase(), states);
      }
      return out;
    });
  }

  // The resource a prop class's state shows for a kind ('framework', 'animation'; Renderer2
  // GetFileName): the state's alias for the kind names another state, whose filename it is; a class
  // with no entry uses the .set's own name; a state it doesn't have, none ('').
  function propStateFile(table, cls, state, kind) {
    const states = table.get(cls);
    if (!states) return cls;
    const s = states.get(state.toLowerCase()), alias = s ? s[kind] : undefined;
    return alias === undefined ? '' : (states.get(alias.toLowerCase()) || {}).filename || '';
  }
  // A state's resource: the state's, else 'single', else the first.
  const pickState = (o, state) => o[(state || 'single').toLowerCase()] || o.single || Object.values(o)[0] || null;

  // A .set animation for playing, as the client reads it (CAnimation::Read): exactly its joint tracks
  // and its movement track when it has one, each track's key bytes matching its key count; bytes
  // after them aren't tracks. parseAnimation's, or null when it doesn't read so.
  function setAnimation(d) {
    if (!d || d.length < 0x3a || cstr(d, 0, 4) !== 'pa!') return null;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    if (dv.getUint16(4, true) !== 0x0301) return null;
    let at = 0x3a;
    for (let i = 0, n = dv.getUint16(18, true) + (dv.getUint32(38, true) ? 1 : 0); i < n; i++) {
      if (at + 24 > d.length) return null;
      const bytes = dv.getUint16(at + 4, true) * 36;
      if (dv.getUint32(at + 12, true) !== bytes || bytes > d.length - at - 24) return null;
      at += 24 + bytes;
    }
    return parseAnimation(d.subarray(0, at));
  }

  // A prop model's framework and animation, for region3d.js's walker to play: those the client links
  // for the class's state (CSettingClass::CreateInstance takes the framework GetFileName(framework,
  // state) names, LinkAnimation the animation GetFileName(animation, state) names: propStateFile; the
  // .set files each resource under its resource name, or under its own name when it is single-state,
  // the first of a name winning). bones: that framework's bones with their parents (parseSkeleton) when
  // it is the framework the parts were placed on, else (and when the state has none) [] and nothing
  // plays; animation: its setAnimation, or null. Each mesh's boneIndex: the bone its vertices were
  // placed on (bind world x minor; a key's last bone, as the placement's key -> world map keeps it),
  // -1 for a static part (on the time-zero pose) or none. A part on bone b moves with
  // boneDeltas(bones, animation, t)[b].
  async function withAnimation(packs, cls, model, skel, d, state) {
    const placed = skel && skel.size && skel.data ? parseSkeleton(skel.data) : [];
    const index = new Map(placed.map((b, i) => [b.key, i]));
    for (const m of model.meshes) m.boneIndex = m.boneKey != null && index.has(m.boneKey) ? index.get(m.boneKey) : -1;
    model.bones = [];
    model.animation = null;
    if (!placed.length || !d) return model;
    const table = await propStates(packs), { named } = setResources(d), multi = d[10] !== 0;
    const find = (list, file) => {
      const key = file.toLowerCase();
      if (!key) return null;
      for (const [name, payload] of list) if ((multi ? name : cls) === key) return payload;
      return null;
    };
    const fw = find(named.frameworks, propStateFile(table, cls, state, 'framework'));
    const bones = fw ? parseSkeleton(fw) : [];
    const same = bones.length === placed.length && bones.every((b, i) => b.key === placed[i].key && b.parent === placed[i].parent && b.world.every((v, k) => v === placed[i].world[k]));
    if (!same) return model;
    const anim = find(named.animations, propStateFile(table, cls, state, 'animation'));
    model.bones = bones;
    model.animation = anim ? setAnimation(anim) : null;
    return model;
  }

  // --- Prop animations (region3d.js's walker plays them) ---
  // A .set animation as the client plays it on a prop's framework (Renderer2 LinkAnimation starts it
  // at time 0, speed 1, looping): every track at the time (track_iterator::GetKey: the keys either
  // side, the position lerped and the rotation slerped), each key's own position (GetFrame only
  // records the "valid" flags), nothing taken off the root; then the parent chain.

  // Ticks into a track at timeMs: looping wraps at the loop's end, else the time stops there.
  function clipTick(timeMs, tps, loopTicks, loop) {
    const tick = Math.max(0, (timeMs * tps) / 1000);
    if (loopTicks <= 0) return 0;
    return loop ? tick % loopTicks : Math.min(tick, loopTicks);
  }

  // D3DXQuaternionSlerp's rule (in doubles): the shorter way round, plain lerp when nearly equal.
  function slerp(q, a, b, t, out) {
    let dot = 0;
    for (let j = 0; j < 4; j++) dot += q[a + j] * q[b + j];
    let s0 = 1 - t, s1 = t;
    if (dot < 0) { s1 = -t; dot = -dot; }
    if (1 - dot > 0.001) {
      const theta = Math.acos(dot), sin = Math.sin(theta);
      s0 = Math.sin(theta * s0) / sin;
      s1 = Math.sin(theta * s1) / sin;
    }
    for (let j = 0; j < 4; j++) out[j] = s0 * q[a + j] + s1 * q[b + j];
  }

  // A track at tick: { pos, rot }, or null without keys. On a key exactly, that key as it is.
  function keyAt(track, tick) {
    const { times, positions: P, rotations: R } = track, n = times.length;
    if (!n) return null;
    const i = keyBefore(times, tick);
    const pos = [P[i * 3], P[i * 3 + 1], P[i * 3 + 2]], rot = [R[i * 4], R[i * 4 + 1], R[i * 4 + 2], R[i * 4 + 3]];
    if (i + 1 >= n || tick <= times[i] || times[i + 1] === times[i]) return { pos, rot };
    const t = (tick - times[i]) / (times[i + 1] - times[i]);
    for (let j = 0; j < 3; j++) pos[j] = (P[(i + 1) * 3 + j] - P[i * 3 + j]) * t + P[i * 3 + j];
    slerp(R, i * 4, (i + 1) * 4, t, rot);
    return { pos, rot };
  }

  // A bone's local matrix from a key: the quaternion's conjugate (a track's rotation is the transpose
  // of the frm's: poseMatrices), position t.
  function keyMatrix(rot, t) {
    let [x, y, z, w] = rot;
    const l = Math.hypot(x, y, z, w) || 1;
    x /= -l; y /= -l; z /= -l; w /= l;
    return new Float64Array([
      1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), t[0],
      2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w), t[1],
      2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y), t[2],
      0, 0, 0, 1]);
  }

  // Each bone's posed world (bone -> framework space) at timeMs (ms from the clip's start; loop
  // false: the last frame holds): row-major Float64Array(16) a bone. Bones past the joint tracks, or
  // whose track has no keys, keep their bind local.
  function posedBoneWorlds(bones, animation, timeMs, loop) {
    const h = animation.header, tps = h.ticksPerSecond || 4800, loopTicks = (h.endFrame - h.startFrame) * h.ticksPerFrame, world = [];
    return bones.map((b, i) => {
      const track = i < h.jointCount ? animation.tracks[i] : null;
      const k = track ? keyAt(track, clipTick(timeMs, tps, track.ticksPerLoop || loopTicks, loop !== false)) : null;
      const local = k ? keyMatrix(k.rot, k.pos) : b.local, parent = b.parent >= 0 ? world[b.parent] : undefined;
      return (world[i] = parent ? mul4(parent, local) : local);
    });
  }

  // Each bone's posed world x inverse(bind world) at timeMs: what a part placed on that bone (bind
  // world x minor x v, a mesh's boneIndex) is multiplied by. A prop's instance matrix is then its
  // placement (region3d.js propMatrix) x this. The clock is the prop's own: a looping clip's time
  // wraps at the clip's length (animationMs) before the tracks are sampled, one that doesn't loop
  // stops there. Row-major Float64Array(16) a bone; inverse: the bones' inverse bind worlds when kept
  // (boneDeltas makes them otherwise).
  function boneDeltas(bones, animation, timeMs, loop, inverse) {
    const length = animationMs(animation), t = Math.max(0, timeMs);
    const world = posedBoneWorlds(bones, animation, loop === false ? Math.min(t, length) : length > 0 ? t % length : 0, loop);
    return world.map((w, i) => mul4(w, inverse ? inverse[i] : invert4(bones[i].world)));
  }

  // Whether every track holds one pose: such an animation never moves anything (pose it once).
  function staticAnimation(animation) {
    return animation.tracks.every((t) => {
      for (let i = 1; i < t.times.length; i++) {
        for (let c = 0; c < 3; c++) if (t.positions[i * 3 + c] !== t.positions[c]) return false;
        for (let c = 0; c < 4; c++) if (t.rotations[i * 4 + c] !== t.rotations[c]) return false;
      }
      return true;
    });
  }

  // A clip's loop in ms (CAnimation::GetTimePerLoop): (end frame - start frame) x ticks a frame.
  const animationMs = (a) => ((a.header.endFrame - a.header.startFrame) * a.header.ticksPerFrame * 1000) / (a.header.ticksPerSecond || 4800);

  function indexOf(d, pat, from) {
    outer: for (let i = from; i + pat.length <= d.length; i++) {
      for (let k = 0; k < pat.length; k++) if (d[i + k] !== pat[k]) continue outer;
      return i;
    }
    return -1;
  }

  // The models a prop's .set gives each state. Its first part lists, after each state's name
  // (UTF-16), the state's objects as "<model>_<bone>__" (ASCII, 208 bytes each: herbs' "normal"
  // state has scene_prop_herb_before_bone01__, its "empty" one scene_prop_herb_after_bone01__);
  // the model is the longest .pmg name (pmg: bases.pmg) that starts the object's name. The
  // skeletons' part after it names states too, with no objects. { state: [model names] } in the
  // file's order, so the first state (the prop's own, before anything happens to it) comes first.
  function setModels(d, pmg) {
    const out = {};
    if (!d) return out;
    const s = new TextDecoder('latin1').decode(d), marks = [];
    for (const m of s.matchAll(/((?:[A-Za-z0-9_]\0){3,})\0\0/g)) marks.push([m.index, 'state', m[1].replace(/\0/g, '').toLowerCase()]);
    for (const m of s.matchAll(/([A-Za-z0-9_+.-]{4,})__\0/g)) marks.push([m.index, 'object', m[1].toLowerCase()]);
    marks.sort((a, b) => a[0] - b[0]);
    let state = null;
    for (const [, kind, name] of marks) {
      if (kind === 'state') { state = name; continue; }
      if (!state) continue;
      for (let i = name.lastIndexOf('_'); i > 0; i = name.lastIndexOf('_', i - 1)) {
        const base = name.slice(0, i);
        if (pmg.has(base)) {
          const list = out[state] || (out[state] = []);
          if (!list.includes(base)) list.push(base);
          break;
        }
      }
    }
    return out;
  }

  // A prop's model in a state: data/gfx/scene/**/<class name>.pmg on its .set's framework for that
  // state (each part at BoneWorld(bone) x its matrix, as characters are placed), else without a
  // skeleton. Props whose model changes with their state (herbs, ore, mushrooms, wells: before and
  // after they're gathered or used) have no model of the class's name: their .set names each
  // state's models (setModels), drawn together on that state's framework (gfx/scene/ first, then
  // gfx/char/: the undersea mythril ore's). No state ('single'): the .set's first. Shared by every
  // prop of that class and state. { file, meshes, hidden, skeleton, bones, animation }: bones and
  // animation, and each mesh's boneIndex, are withAnimation's.
  async function propModel(packs, cls, out, state) {
    state = (state || 'single').toLowerCase();
    return packs.once('propmodel:' + cls.name + ':' + state, async () => {
      const bases = out.bases;
      const scene = (list) => (list || []).filter((p) => p.startsWith('gfx/scene/')).sort();
      const sceneFirst = (list) => (list || []).slice().sort((a, b) => (!a.startsWith('gfx/scene/')) - (!b.startsWith('gfx/scene/')) || cmp(a, b));
      for (const p of scene(bases.pmg.get(cls.name))) {
        const setPath = p.slice(0, -4) + '.set';
        const setD = packs.has(setPath) ? await packs.read(setPath) : null;
        const skels = setD ? setSkeletons(setD) : {};
        const skel = skels[state] || skels.single || Object.values(skels)[0] || null;
        if (skel) skel.path = setPath;
        const m = await convertMesh(packs, p, skel && skel.size ? skel : null, out, false, setD && setStatics(setD, state));
        if (m && m.meshes.length) return withAnimation(packs, cls.name, m, skel, setD, state);
      }
      for (const setPath of sceneFirst(bases.set.get(cls.name))) {
        const d = await packs.read(setPath), models = setModels(d, bases.pmg), states = Object.keys(models);
        const st = models[state] ? state : states[0];
        if (!st) continue;
        const skels = setSkeletons(d);
        const skel = skels[st] || skels.single || Object.values(skels)[0] || null;
        if (skel) skel.path = setPath;
        // Each model from the .set's own folder when it has one there.
        const dir = setPath.slice(0, setPath.lastIndexOf('/') + 1);
        const all = { file: null, meshes: [], hidden: 0, skeleton: skel && skel.path || null };
        const statics = setStatics(d, st);
        for (const name of models[st]) {
          const paths = sceneFirst(bases.pmg.get(name));
          const p = paths.find((q) => q.startsWith(dir) && !q.slice(dir.length).includes('/')) || paths[0];
          const m = p && await convertMesh(packs, p, skel && skel.size ? skel : null, out, false, statics);
          if (!m) continue;
          all.file = all.file || p;
          all.meshes.push(...m.meshes);
          all.hidden += m.hidden;
        }
        if (all.meshes.length) return withAnimation(packs, cls.name, all, skel, d, state);
      }
      return null;
    });
  }

  // A prop page's model: the first of its class ids (db/propdb.xml ClassID) that has one, in its
  // first state. { id, name, file, meshes, hidden, textures, texinfo, dyes: [] }; meshes empty when
  // none of them has a model; null when none of them is a class.
  async function convertProp(packs, ids) {
    const classes = await propClasses(packs);
    const out = { textures: {}, texinfo: {}, bases: byBase(packs), mats: await materials(packs) };
    let found = null;
    for (const id of [].concat(ids).map((i) => parseInt(i, 10))) {
      const cls = classes.get(id);
      if (!cls || !cls.name) continue;
      if (!found) found = { id: String(id), name: cls.name };
      const m = await propModel(packs, cls, out, null);
      // Not kept for another visit (the viewer holds what it shows).
      packs.memo.delete('propmodel:' + cls.name + ':single');
      if (m && m.meshes.some((x) => x.tris)) { found = { id: String(id), name: cls.name, ...m }; break; }
    }
    if (!found) return null;
    return { meshes: [], hidden: 0, ...found, textures: out.textures, texinfo: out.texinfo, dyes: [] };
  }

  // A prop part's material, as the walker and the prop viewer draw it. Nearly every prop's material
  // doesn't take the main light (rs.mainLight false): no scene lighting at all, the vertex colors are
  // the light (baked into the model). The part's color is its vertex color times (the prop's color
  // + 1) / 512 (CRC_Mesh::ColorOverride: white halves it, the 0x80 grey most props carry quarters
  // it), passed per prop as the instance color. The render state's first stage mixes it with the
  // texture (D3DTOP_*: ADDSIGNED texture + color - 0.5, MODULATE2X / 4X twice / four times their
  // product); the second stage scales that by the material's gloss map (x4 or x2, read by the way
  // the surface faces the light: Gloss, or the view: Sphere), which is where the lit and the shaded
  // sides come from. A second stage on the shadow map counts as unshadowed (x1).
  // { mat, unlit, override }: unlit materials, and lit ones drawn by litMaterial (override), take the
  // instance color (partColor).
  // partAlpha: the part's own see-through flag (parsePmg's alpha). On an opaque material (a light
  // shaft modelled with the wall's texture) the part is still drawn blended by its vertex alpha, behind
  // nothing it hides: alpha blending, no depth writes, the alpha test only cutting what is fully clear.
  // light: the region's main light (litUniforms), from the region walker: lit parts (rs.mainLight)
  // whose render state litMaterial can draw are lit by it as the client lights them; without it (the
  // prop pages' viewer) they keep the scene's lights.
  const STAGE_OPS = { ADDSIGNED: 0, MODULATE2X: 1, MODULATE: 2, SELECTARG1: 3, MODULATE4X: 4, ADD: 5, SELECTARG2: 6 };
  function blendPart(T, mat, rs) {
    if (rs && rs.blend && !(rs.blend[0] === 'ONE' && rs.blend[1] === 'ZERO')) return;
    mat.transparent = true; mat.blending = T.NormalBlending; mat.depthWrite = false; mat.alphaTest = 1.5 / 255;
  }
  function propMaterial(T, rs, map, gloss, partAlpha, light) {
    if (rs && rs.mainLight && light && litStages(rs, gloss)) {
      // Lit by the main light as the client lights them. The vertex colors are the D3D diffuse (or
      // whichever color the state takes from them), after CRC_Mesh::ColorOverride: the client scales
      // every prop mesh's vertex colors by (the prop's color + 1) / 512, lit or not (the framework's
      // mesh linking calls it for each mesh, with no check of the material: Renderer2D
      // pleione__CRC_Mesh.cpp ColorOverride, _unnamed_005.cpp FUN_100e6e95; terrain blocks always
      // get b1 to b9, PleioneD CPropEntity::CreateTerrainBlock), so the white of a terrain block comes
      // to the ground's 0x80.
      // The state's blending, depth and alpha test as written: the alpha is the stages' (a terrain
      // block's gloss states take the vertex alpha, their texture's alpha being the specular mask).
      const mat = litMaterial(T, rs, map, light, { partAlpha, modifier: gloss });
      applyRS(T, mat, rs);
      if (partAlpha) blendPart(T, mat, rs);
      return { mat, unlit: false, override: true };
    }
    if (!(rs && !rs.mainLight)) {
      // Lit parts (the ground pieces under buildings, terrain blocks: they take the main light like
      // the ground) carry white vertex colors where the ground's points carry 0x80: white is their
      // neutral, so the color is used as it is, not doubled (doubled, they drew twice as bright as
      // the ground around them).
      const mat = new T.MeshLambertMaterial({ map, vertexColors: true, side: T.DoubleSide, alphaTest: rs && rs.alphatest != null ? rs.alphatest : 0.5 });
      if (rs && rs.blend && !(rs.blend[0] === 'ONE' && rs.blend[1] === 'ZERO')) applyRS(T, mat, rs);
      // The lit ground pieces (terrain blocks): their texture's alpha is a gloss mask for the
      // specular stage (MODULATEALPHA_ADDCOLOR), not see-through; the alpha is the vertex's.
      if (rs && rs.op1 === 'MODULATEALPHA_ADDCOLOR') mat.alphaTest = 0;
      // (three.js already multiplies in the vertex alpha: the colors have four channels.)
      if (partAlpha) blendPart(T, mat, rs);
      return { mat, unlit: false };
    }
    const op = rs.op in STAGE_OPS ? STAGE_OPS[rs.op] : 1;
    // The alpha is the texture's unless the state's alpha, or the part, takes the vertex alpha.
    const texAlpha = !(rs.vertexAlpha || partAlpha);
    gloss = rs.gloss ? gloss : null;
    const glossMode = gloss && (rs.op1 === 'MODULATE4X' || rs.op1 === 'MODULATE2X') ? (/sphere/i.test(rs.tc1) ? 1 : /gloss/i.test(rs.tc1) ? 2 : 0) : 0;
    const glossScale = rs.op1 === 'MODULATE4X' ? '4.0' : '2.0';
    // In the walker (a light given), the atmosphere's Global color on parts whose material takes it.
    const glb = !!(light && rs.glbOvr);
    // In the walker, Gloss coordinates against its main light's direction (WALKER_TOWARD).
    const sun = !!(light && glossMode === 2);
    const mat = new T.MeshLambertMaterial({ map, vertexColors: true, side: T.DoubleSide });
    mat.defines = { MW_OP: map ? op : 6 };
    if (glossMode) mat.defines.MW_GLOSS = glossMode;
    if (glb) mat.defines.MW_GLB = 1;
    mat.customProgramCacheKey = () => 'mwr' + (map ? op : 6) + (texAlpha ? 't' : '') + glossMode + glossScale + (glb ? 'g' : '') + (sun ? 's' : '');
    mat.onBeforeCompile = (s) => {
      if (glossMode) s.uniforms.mwGloss = { value: gloss };
      if (glb) s.uniforms.mwGlb = GLOBAL_TINT;
      if (sun) s.uniforms.mwToward = WALKER_TOWARD;
      s.fragmentShader = (glossMode ? 'uniform sampler2D mwGloss;\n' : '') + (glb ? 'uniform vec3 mwGlb;\n' : '') + (sun ? 'uniform vec3 mwToward;\n' : '') + s.fragmentShader;
      s.fragmentShader = s.fragmentShader
        .replace('#include <color_fragment>', '#if defined( USE_COLOR_ALPHA )\n vec3 mwD = vColor.rgb;' + (texAlpha ? '' : ' diffuseColor.a *= vColor.a;') + '\n#else\n vec3 mwD = vec3( 0.5 );\n#endif')
        .replace('#include <normal_fragment_begin>', 'float faceDirection = gl_FrontFacing ? 1.0 : - 1.0;\nvec3 normal = normalize( vNormal );\nvec3 nonPerturbedNormal = normal;')
        .replace('#include <map_fragment>', '#ifdef USE_MAP\n vec4 mwTex = texture2D( map, vMapUv );\n diffuseColor.a *= mwTex.a;\n#endif')
        .replace('#include <opaque_fragment>', [
          'vec3 mwC = mwD;',
          '#ifdef USE_MAP',
          '#if MW_OP == 0', ' mwC = clamp( mwTex.rgb + mwD - 0.5, 0.0, 1.0 );',
          '#elif MW_OP == 1', ' mwC = clamp( 2.0 * mwTex.rgb * mwD, 0.0, 1.0 );',
          '#elif MW_OP == 2', ' mwC = mwTex.rgb * mwD;',
          '#elif MW_OP == 3', ' mwC = mwTex.rgb;',
          '#elif MW_OP == 4', ' mwC = clamp( 4.0 * mwTex.rgb * mwD, 0.0, 1.0 );',
          '#elif MW_OP == 5', ' mwC = clamp( mwTex.rgb + mwD, 0.0, 1.0 );',
          '#endif', '#endif',
          '#ifdef MW_GLOSS',
          '#if MW_GLOSS == 1',
          ' vec2 mwG = vec2( 0.51 + 0.49 * normal.x, 0.51 - 0.49 * normal.y );',
          '#else',
          // The world normal (the drawn space mirrors the game's y, so the light's z turns).
          ' vec3 mwN = normalize( ( vec4( normal, 0.0 ) * viewMatrix ).xyz );',
          ' vec2 mwG = vec2( 0.0, 0.5 + 0.49 * dot( mwN, ' + (sun ? '-mwToward' : 'normalize( vec3( -0.5, -1.0, 0.559 ) )') + ' ) );',
          '#endif',
          ' mwC = clamp( ' + glossScale + ' * texture2D( mwGloss, mwG ).rgb * mwC, 0.0, 1.0 );',
          '#endif',
          '#ifdef MW_GLB', ' mwC *= mwGlb;', '#endif',
          'outgoingLight = mwC;',
          '#include <opaque_fragment>'].join('\n'));
    };
    applyRS(T, mat, rs);
    // Mirror floors (blend ONE, SRCALPHA: a castle hall's polished floor): the game draws the room
    // mirrored underneath first and adds it, darkened by the floor's alpha, to the floor's color.
    // With no mirrored room drawn, what is behind is the sky (or nothing): the floor stands alone.
    if (rs.blend && rs.blend[0] === 'ONE' && rs.blend[1] === 'SRCALPHA') {
      mat.transparent = false; mat.blending = T.NormalBlending; mat.depthWrite = true;
    }
    if (partAlpha) blendPart(T, mat, rs);
    return { mat, unlit: true };
  }
  // The prop color a part takes: its color map's digit N picks the prop's Nth color (b1 to b9);
  // none, white. As (color + 1) / 512 per channel.
  function partColor(colormap, colors) {
    const m = /(\d)/.exec(colormap || ''), n = m ? +m[1] : 0;
    const c = n >= 1 && n <= 9 && colors && colors[n - 1] != null ? colors[n - 1] : 0xffffff;
    return [(((c >>> 16) & 255) + 1) / 512, (((c >>> 8) & 255) + 1) / 512, ((c & 255) + 1) / 512];
  }

  // ======================================================================================
  // Materials that receive the main light (the ground, terrain blocks), for the region walker
  // ======================================================================================
  // The client draws a material whose ReceiveMainLight is set with its one directional light, the
  // main light, switched on (rendering_order::Apply calls CRenderStateMgr::EnableMainLight with the
  // material's ReceiveMainLight: Renderer2D pleione__rendering_order.cpp), under the render state's
  // own D3D9 fixed-function lighting (summarizeRenderState's lighting: the ground's rs_terrain and
  // rs_terrain_gloss, the terrain blocks' rs_terrain_obj). D3D9 lights each vertex:
  //   color = saturate(emissive + ambient x (D3DRS_AMBIENT + the light's ambient)
  //                    + diffuse x the light's diffuse x max(0, N . toward the light)),
  //   alpha = the diffuse's alpha,
  // each of emissive, ambient and diffuse being the vertex color (D3DMCS_COLOR1) or the state's
  // material color, as the state says; then each pixel runs the state's texture stages on it
  // (litCascade). The ground's states take the vertex color as the diffuse and white as the ambient:
  // level ground comes out texture x 4 x (the light's ambient + 0x80 x its diffuse x 0.8).
  // There is no specular: the client reads rs_misc's Specular but never sets D3DRS_SPECULARENABLE
  // (CRenderStateMgr::SetRenderState(render_state)), and these meshes carry no specular color, so a
  // stage's SPECULAR is black. A stage reading the shadow target (TexCoord Shadow) reads its clear
  // color, 0x808080 (CRendererContext and CShadowBlur clear it so; the walker casts no shadows): x2
  // on MODULATE2X is neutral. The light: litUniforms (region3d.js regionLight fills it).
  const LIT_COLOR_OPS = new Set(['MODULATE', 'MODULATE2X', 'MODULATE4X', 'ADD', 'ADDSIGNED', 'SELECTARG1', 'SELECTARG2',
    'MODULATEALPHA_ADDCOLOR', 'MODULATEINVALPHA_ADDCOLOR']);
  const LIT_ALPHA_OPS = new Set(['MODULATE', 'MODULATE2X', 'MODULATE4X', 'ADD', 'ADDSIGNED', 'SELECTARG1', 'SELECTARG2']);
  const LIT_ARGS = new Set(['TEXTURE', 'DIFFUSE', 'CURRENT', 'SPECULAR']);
  // The arguments an op reads.
  const litArgs = (op, a1, a2) => (op === 'SELECTARG1' ? [a1] : op === 'SELECTARG2' ? [a2] : [a1, a2]);
  // The stages that run (up to the first DISABLE, as D3D9 stops there) when litMaterial can draw the
  // state: lighting on, colors from the vertex or the material, the ops above, a texture read only as
  // the material's own on the first stage (TexCoord Vertex) or the shadow target (TexCoord Shadow).
  // Null otherwise (gloss and sphere maps, TEMP, TFACTOR: those keep the scene's lights).
  // modifier: the part has its material's GlossTexture to give stage 1 (readsModifier).
  function litStages(rs, modifier) {
    const L = rs && rs.lighting;
    if (!L || !rs.stages) return null;
    if ([L.diffuseSrc, L.ambientSrc, L.emissiveSrc].some((s) => s !== 'COLOR1' && s !== 'MATERIAL')) return null;
    const end = rs.stages.findIndex((s) => s[0] === 'DISABLE');
    const run = end < 0 ? rs.stages : rs.stages.slice(0, end);
    const mod = !!modifier && readsModifier(rs);
    const ok = run.length && run.every(([op, a1, a2, aop, aa1, aa2, tc], i) => LIT_COLOR_OPS.has(op) && LIT_ALPHA_OPS.has(aop) &&
      litArgs(op, a1, a2).concat(litArgs(aop, aa1, aa2)).every((a) => LIT_ARGS.has(a) &&
        (a !== 'TEXTURE' || tc === 'Shadow' || (i === 0 && tc === 'Vertex') || (i === 1 && tc === 'Vertex' && mod))));
    return ok ? run : null;
  }
  // Whether stage 1 reads the material's GlossTexture as a plain texture at the mesh's UVs. The client
  // binds the content texture to stage 0, then (rendering_order::SetModifierTexture, debug Renderer2D
  // 1002d4d5) the shadow target where the state receives shadows (a TexCoord Shadow stage), else the
  // material's GlossTexture to stage 1. rs_terrain_obj_cs does that (stage 1: MODULATE2X TEXTURE
  // CURRENT): town walls and fountains (Dunbarton's square). Found by G13Web's check against the game.
  function readsModifier(rs) {
    if (!rs || !rs.gloss || !rs.stages || rs.stages.some((s) => s[6] === 'Shadow')) return false;
    const end = rs.stages.findIndex((s) => s[0] === 'DISABLE');
    const s = (end < 0 ? rs.stages : rs.stages.slice(0, end))[1];
    return !!s && s[6] === 'Vertex' && litArgs(s[0], s[1], s[2]).concat(litArgs(s[3], s[4], s[5])).includes('TEXTURE');
  }
  // The stages as GLSL (D3D9's D3DTOP_* formulas, each stage clamped to 0..1): mwCur from mwTex (the
  // texture), mwLit (DIFFUSE) and the previous stage (CURRENT; the diffuse on the first). alphaDiffuse:
  // the final alpha comes from the vertex (DIFFUSE) somewhere along the way.
  function litCascade(run) {
    const lines = ['vec4 mwCur = mwLit;'];
    let alphaDiffuse = true;
    run.forEach(([op, a1, a2, aop, aa1, aa2, tc], i) => {
      const arg = (a) => (a === 'TEXTURE' ? (tc === 'Shadow' ? 'vec4( vec3( 128.0 / 255.0 ), 1.0 )' : i === 1 ? 'mwTex1' : 'mwTex')
        : a === 'DIFFUSE' ? 'mwLit' : a === 'SPECULAR' ? 'vec4( 0.0 )' : 'mwP' + i);
      const f = (o, x, y, p) => {
        const X = arg(x) + '.' + p, Y = arg(y) + '.' + p;
        return o === 'MODULATE' ? X + ' * ' + Y : o === 'MODULATE2X' ? '2.0 * ' + X + ' * ' + Y : o === 'MODULATE4X' ? '4.0 * ' + X + ' * ' + Y
          : o === 'ADD' ? X + ' + ' + Y : o === 'ADDSIGNED' ? X + ' + ' + Y + ' - 0.5' : o === 'SELECTARG1' ? X : o === 'SELECTARG2' ? Y
          : o === 'MODULATEALPHA_ADDCOLOR' ? X + ' + ' + arg(x) + '.a * ' + Y : X + ' + ( 1.0 - ' + arg(x) + '.a ) * ' + Y;
      };
      lines.push('vec4 mwP' + i + ' = mwCur;',
        'mwCur.rgb = clamp( ' + f(op, a1, a2, 'rgb') + ', 0.0, 1.0 );',
        'mwCur.a = clamp( ' + f(aop, aa1, aa2, 'a') + ', 0.0, 1.0 );');
      const used = litArgs(aop, aa1, aa2);
      alphaDiffuse = used.includes('DIFFUSE') || (used.includes('CURRENT') && alphaDiffuse);
    });
    return { code: lines.join('\n'), alphaDiffuse };
  }
  const glslVec4 = (c) => 'vec4( ' + c.map((x) => (+x || 0).toFixed(6)).join(', ') + ' )';
  // A lit material (rs.lighting, litStages) lit by `light` (litUniforms). The lighting runs per vertex,
  // as D3D9's does (Gouraud), on the stored normals (no turning for back faces: the client's states
  // cull or draw both sides with the same normal). opts.partAlpha: the part is see-through by its vertex
  // alpha (propMaterial); opts.modifier: the material's GlossTexture, for a state whose stage 1 reads it
  // (readsModifier), sampled at the mesh's UVs as mwTex1.
  function litMaterial(T, rs, map, light, opts) {
    const o = opts || {}, L = rs.lighting, mod = !!(o.modifier && readsModifier(rs)), run = litStages(rs, mod);
    const mat = new T.MeshLambertMaterial({ map, vertexColors: true, side: T.DoubleSide });
    // COLORVERTEX off makes every color the material's.
    const color = (src, m) => (L.colorVertex && src === 'COLOR1' ? 'mwVc' : glslVec4(m));
    const g = L.global;
    const vertex = [
      '#if defined( USE_COLOR_ALPHA )', ' vec4 mwVc = vColor;', '#elif defined( USE_COLOR ) || defined( USE_INSTANCING_COLOR )',
      ' vec4 mwVc = vec4( vColor, 1.0 );', '#else', ' vec4 mwVc = vec4( 1.0 );', '#endif',
      'vec3 mwN = normalize( transformedNormal );',
      'float mwNL = max( dot( mwN, normalize( ( viewMatrix * vec4( mwLightToward, 0.0 ) ).xyz ) ), 0.0 );',
      'vec4 mwCd = ' + color(L.diffuseSrc, L.diffuse) + ';',
      'vec3 mwCa = ' + color(L.ambientSrc, L.ambient) + '.rgb;',
      'vec3 mwCe = ' + color(L.emissiveSrc, L.emissive) + '.rgb;',
      'vec3 mwGa = ' + glslVec4([((g >>> 16) & 255) / 255, ((g >>> 8) & 255) / 255, (g & 255) / 255, 0]) + '.rgb;',
      'mwLit = vec4( clamp( mwCe + mwCa * ( mwGa + mwLightAmbient ) + mwCd.rgb * mwLightDiffuse * mwNL, 0.0, 1.0 ), mwCd.a );',
    ].join('\n');
    const { code, alphaDiffuse } = litCascade(run);
    const alpha = 'diffuseColor.a = mwCur.a;' + (o.partAlpha && !alphaDiffuse ? '\n#if defined( USE_COLOR_ALPHA )\n diffuseColor.a *= vColor.a;\n#endif' : '');
    const key = 'mwlit|' + (mod ? 'm|' : '') + vertex + '|' + code + '|' + alpha;
    mat.customProgramCacheKey = () => key;
    const tex1 = mod ? ' vec4 mwTex1 = texture2D( mwModifier, vMapUv );\n' : '';
    mat.onBeforeCompile = (s) => {
      s.uniforms.mwLightAmbient = light.ambient;
      s.uniforms.mwLightDiffuse = light.diffuse;
      s.uniforms.mwLightToward = light.toward;
      if (mod) s.uniforms.mwModifier = { value: o.modifier };
      s.vertexShader = 'uniform vec3 mwLightAmbient;\nuniform vec3 mwLightDiffuse;\nuniform vec3 mwLightToward;\nvarying vec4 mwLit;\n' +
        s.vertexShader.replace('#include <fog_vertex>', '#include <fog_vertex>\n' + vertex);
      s.fragmentShader = 'varying vec4 mwLit;\n' + (mod ? 'uniform sampler2D mwModifier;\n' : '') + s.fragmentShader
        .replace('#include <map_fragment>', '#ifdef USE_MAP\n vec4 mwTex = texture2D( map, vMapUv );\n' + tex1 +
          '#else\n vec4 mwTex = vec4( 1.0 );\n' + (mod ? ' vec4 mwTex1 = vec4( 1.0 );\n' : '') + '#endif')
        .replace('#include <color_fragment>', code + '\n' + alpha)
        .replace('#include <opaque_fragment>', 'outgoingLight = mwCur.rgb;\n#include <opaque_fragment>');
    };
    return mat;
  }
  // The main light's uniforms, shared by every lit material (changing them recompiles nothing):
  // l = { ambient, diffuse: the D3DLIGHT9's colors [r, g, b], toward: toward the light in the drawn
  // space [x, y, z] }.
  function litUniforms(T, l) {
    return { ambient: { value: new T.Vector3(...l.ambient) }, diffuse: { value: new T.Vector3(...l.diffuse) },
      toward: { value: new T.Vector3(...l.toward).normalize() } };
  }

  // ======================================================================================
  // Access to the packs: a folder the user picks, kept in IndexedDB
  // ======================================================================================

  function idb() {
    return new Promise((resolve, reject) => {
      const r = indexedDB.open('MabiWiki3D', 1);
      r.onupgradeneeded = () => r.result.createObjectStore('kv');
      r.onsuccess = () => resolve(r.result);
      r.onerror = () => reject(r.error);
    });
  }
  async function idbGet(key) {
    if (!root.indexedDB) return null;
    const db = await idb();
    return new Promise((resolve, reject) => {
      const r = db.transaction('kv').objectStore('kv').get(key);
      r.onsuccess = () => resolve(r.result);
      r.onerror = () => reject(r.error);
    });
  }
  async function idbSet(key, value) {
    if (!root.indexedDB) return;
    const db = await idb();
    return new Promise((resolve, reject) => {
      const tx = db.transaction('kv', 'readwrite');
      tx.objectStore('kv').put(value, key);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
  }

  let packsPromise = null; // this session's packs

  // The .pack files in a picked folder: its package\ folder, or the folder itself.
  async function packFilesIn(dir) {
    let pkg = dir;
    try { pkg = await dir.getDirectoryHandle('package'); } catch (e) { /* maybe the package folder itself */ }
    const files = [];
    for await (const [name, h] of pkg.entries()) {
      if (h.kind === 'file' && /\.pack$/i.test(name)) files.push(await h.getFile());
    }
    return files;
  }

  async function usePackFiles(files) {
    const list = [...files].filter((f) => /\.pack$/i.test(f.name));
    if (!list.length) throw new Error('nopacks');
    packsPromise = packsLib().then((lib) => lib.Packs.open(list));
    return packsPromise;
  }

  // Packs another part of the page already opened (MabiPacks.open: the wiki's preparer), so the
  // game's files aren't asked for twice in one visit.
  function usePacks(packs) {
    packsPromise = Promise.resolve(packs);
    return packsPromise;
  }

  let hostedTried = false;

  // Where access stands: 'ready' (packs open), 'allow' (a kept folder needs a click), 'choose'. A
  // hosted copy (MABIWIKI_MODELS) reads its own model files; without them (not exported with
  // models, or opened from disk) the reader's game folder still works.
  async function accessState() {
    if (packsPromise) return 'ready';
    if (root.MABIWIKI_MODELS && !hostedTried) {
      hostedTried = true;
      const hosted = await packsLib().then(() => packClasses().HostedPacks.open(root.MABIWIKI_MODELS)).catch(() => null);
      if (hosted) { packsPromise = Promise.resolve(hosted); return 'ready'; }
    }
    if (!root.showDirectoryPicker) return 'choose';
    const handle = await idbGet('folder').catch(() => null);
    if (!handle) return 'choose';
    const perm = await handle.queryPermission({ mode: 'read' }).catch(() => 'denied');
    if (perm === 'granted') {
      const files = await packFilesIn(handle).catch(() => []);
      if (files.length) { await usePackFiles(files); return 'ready'; }
      return 'choose';
    }
    return 'allow';
  }

  // From a click: ask for the kept folder again, or pick one.
  async function allowKept() {
    const handle = await idbGet('folder');
    if (!handle || (await handle.requestPermission({ mode: 'read' })) !== 'granted') return false;
    const files = await packFilesIn(handle);
    if (!files.length) return false;
    await usePackFiles(files);
    return true;
  }
  async function chooseFolder() {
    return useFolder(await root.showDirectoryPicker({ id: 'mabinogi', mode: 'read' }));
  }
  // The game folder with write access, for saving a file into it (a map download goes to data\...): asked
  // for from a click, before anything slow, as the browser wants (requestPermission needs the click's
  // activation). The kept folder, allowed to write; else one picked now, which must be the game folder (it
  // has the package folder) and is kept. Null where the browser can't write to folders (the page then
  // downloads as usual); an AbortError when the reader cancels; an Error when the folder isn't the game's.
  async function writableGameFolder() {
    if (!root.showDirectoryPicker) return null;
    let handle = await idbGet('folder').catch(() => null);
    if (handle) {
      const ok = (await handle.queryPermission({ mode: 'readwrite' }).catch(() => 'denied')) === 'granted' ||
        (await handle.requestPermission({ mode: 'readwrite' }).catch(() => 'denied')) === 'granted';
      if (ok) return handle;
    }
    handle = await root.showDirectoryPicker({ id: 'mabinogi', mode: 'readwrite' });
    if (!(await packFilesIn(handle).catch(() => [])).length) throw new Error('That isn\'t the Mabinogi folder: it has no package folder.');
    await idbSet('folder', handle).catch(() => {});
    return handle;
  }
  // Writes blob into folder at path ('data/gfx/gui/map_jpg/minimap_x.jpg'), making the folders on the way
  // and replacing a file already there. Returns where it went, as the reader sees it
  // ('MabiPro\data\gfx\gui\map_jpg\minimap_x.jpg').
  async function writeIntoFolder(folder, path, blob) {
    const parts = String(path).replace(/\\/g, '/').split('/').filter(Boolean), name = parts.pop();
    let dir = folder;
    for (const p of parts) dir = await dir.getDirectoryHandle(p, { create: true });
    const file = await dir.getFileHandle(name, { create: true });
    const w = await file.createWritable();
    await w.write(blob);
    await w.close();
    return [folder.name, ...parts, name].join('\\');
  }
  // A folder handle the page has (picked, or kept and allowed) as the game folder: kept for later.
  async function useFolder(handle) {
    const files = await packFilesIn(handle);
    if (!files.length) return false;
    await idbSet('folder', handle).catch(() => {});
    await usePackFiles(files);
    return true;
  }

  // ======================================================================================
  // A hosted copy's setup with 3D: the model files it reads (HostedPacks)
  // ======================================================================================
  // models: [{ kind: 'item' | 'race' | 'prop', id, row, ids (a prop's class ids) }], what the wiki's
  // pages show. Each goes through the converters (a race through its poses too, a prop through its
  // class ids until one has a model, db/propdb.xml included) as the viewer would, noting the files read. Those,
  // plus every skeleton and material define (looked up by name: what the converters find among
  // them must stay the same), go under dir (the site's MabiWiki/models/ folder, a
  // FileSystemDirectoryHandle, or a zipWriter where the browser can't write to a folder) with
  // index.json. motion.xml (~60 MB) doesn't: index.json carries motionIndex's list.
  // progress(stage ('models', 'files'), done, total).
  async function exportModels(models, dir, progress) {
    const packs = packsPromise && await packsPromise;
    if (!packs || isHosted(packs)) throw new Error('The game\'s files aren\'t open.');
    const rec = new (packClasses().RecordingPacks)(packs);
    let failed = 0;
    for (let i = 0; i < models.length; i++) {
      const m = models[i];
      try {
        if (m.kind === 'item') await convertItem(rec, m.id, m.row);
        else if (m.kind === 'prop') await convertProp(rec, m.ids || [m.id]);
        else {
          const model = await convertRace(rec, m.id, m.row, {});
          if (model) await racePoses(rec, model);
        }
      } catch (e) {
        failed++;
        if (root.console) console.warn('[MabiWikiViewer] export', m.kind, m.id, e);
      }
      if (i % 10 === 9 || i === models.length - 1) progress('models', i + 1, models.length);
    }
    for (const n of packs.entries.keys()) {
      const model = n.startsWith('gfx/char/') || n.startsWith('gfx/scene/');
      if ((n.startsWith('material/_define/') && n.endsWith('.xml')) || (model && n.endsWith('.frm'))) rec.seen.add(n);
    }
    const motions = [...await motionIndex(rec)];
    rec.seen.delete('db/motion.xml');

    // Folders below dir, made as needed (one promise each, so workers don't race).
    const dirs = new Map([['', Promise.resolve(dir)]]);
    const folder = (path) => {
      if (!dirs.has(path)) {
        const cut = path.lastIndexOf('/');
        dirs.set(path, folder(cut < 0 ? '' : path.slice(0, cut)).then((d) => d.getDirectoryHandle(path.slice(cut + 1), { create: true })));
      }
      return dirs.get(path);
    };
    const write = !dir.getDirectoryHandle ? (path, data) => dir.write(path, data) : async (path, data) => {
      const cut = path.lastIndexOf('/');
      const d = await folder(cut < 0 ? '' : path.slice(0, cut));
      const w = await (await d.getFileHandle(path.slice(cut + 1), { create: true })).createWritable();
      await w.write(data);
      await w.close();
    };
    // Kept as the pack names them when every folder and file name is plain (any OS, any host).
    const plain = (n) => n.split('/').every((s) => /^[a-z0-9_\-.()]+$/.test(s) && s !== '.' && s !== '..' && !s.endsWith('.'));

    const names = [...rec.seen].sort(cmp);
    const files = [];
    let next = 0, done = 0, bytes = 0;
    const worker = async () => {
      while (next < names.length) {
        const i = next++, n = names[i];
        const r = await packs.raw(n);
        if (r) {
          const path = plain(n) ? n : 'other/' + i + '.bin';
          await write(path, r.data);
          const e = packs.entries.get(n);
          files.push([n, path, e.seed >>> 0, e.size, r.compressed ? 1 : 0]);
          bytes += r.data.length;
        }
        if (++done % 25 === 0 || done === names.length) progress('files', done, names.length);
      }
    };
    await Promise.all(Array.from({ length: 6 }, worker));
    files.sort((a, b) => cmp(a[0], b[0]));
    const index = JSON.stringify({ version: 1, files, motions });
    await write('index.json', index);
    return { models: models.length, failed, files: files.length, bytes: bytes + index.length };
  }

  // ======================================================================================
  // three.js
  // ======================================================================================

  let threePromise = null;
  function ensureThree() {
    if (root.THREE) return Promise.resolve(root.THREE);
    if (!threePromise) {
      threePromise = new Promise((resolve, reject) => {
        const s = document.createElement('script');
        s.src = BASE() + 'lib/three-bundle.min.js';
        s.onload = () => (root.THREE ? resolve(root.THREE) : reject(new Error('three.js')));
        s.onerror = () => { threePromise = null; reject(new Error('three.js')); };
        document.head.appendChild(s);
      });
    }
    return threePromise;
  }

  // ======================================================================================
  // Dyes
  // ======================================================================================
  // A part's colormap names its color: a digit 1-3 is dye slot N (App_ColorN), whatever the
  // letters before it (c clothes, i dropped item, h head, s shoes, g gloves, w wings, tr/tl/tb
  // tools...). 4 and up, or no digit, are fixed: mid grey, the texture as it is. 'skin' and 'hair'
  // take the character's colors.
  function slotOf(colormap) {
    const c = (colormap || '').toLowerCase();
    if (c === 'skin' || c === 'hair') return c;
    const m = /(\d)/.exec(c);
    const n = m ? +m[1] : 0;
    return n >= 1 && n <= 3 ? n : 0;
  }
  // A color name nothing sets is white in the game (CRC_Mesh::ColorOverride: the vertex color
  // times (color + 1) / 512), and so is hair with no hair item.
  const FIXED = { 0: '#ffffff', skin: '#f2d4c0', hair: '#ffffff' };

  // The first texture stage of the part's render state: D3DTOP_* -> how the texture and the lit
  // color mix. Character materials use ADDSIGNED (texture + color - 0.5); _1x ones MODULATE2X.
  const OPS = { ADDSIGNED: 0, MODULATE2X: 1, MODULATE: 2, SELECTARG1: 3, MODULATE4X: 4, ADD: 5 };

  function hexRgb(hex) {
    const n = parseInt((hex || '#808080').slice(1), 16);
    return [((n >> 16) & 255) / 255, ((n >> 8) & 255) / 255, (n & 255) / 255];
  }

  // ======================================================================================
  // Character materials (the viewers and makeCreature)
  // ======================================================================================

  // A texture as the client samples it: linear, no mipmaps (MipFilter NONE), addressed as the
  // render state's first sampler says (CLAMP on characters, monsters and items); gloss maps WRAP.
  // img: decodeDds's; info: the texture's texinfo.
  function characterTexture(T, img, info) {
    const t = new T.DataTexture(img.px, img.w, img.h);
    const addr = (info && info.rs && info.rs.addr) || ['WRAP', 'WRAP'];
    const wrap = (a) => (a === 'CLAMP' ? T.ClampToEdgeWrapping : a === 'MIRROR' ? T.MirroredRepeatWrapping : T.RepeatWrapping);
    t.wrapS = wrap(addr[0]); t.wrapT = wrap(addr[1]);
    t.magFilter = T.LinearFilter;
    t.minFilter = T.LinearFilter;
    t.generateMipmaps = false;
    t.flipY = false;    // D3D UVs: v = 0 is the first row
    t.needsUpdate = true;
    return t;
  }

  // Our own choice, not the game's render state: a part on an opaque state whose alpha is the
  // texture's (not rs.vertexAlpha) and whose vertex color is all black with alpha under 255 (the HP
  // 300 potion's bottle, alpha 0~76 around the red inside; 46 parts in all) is a "shell", drawn
  // see-through, in its color at its vertex alpha (at least a little), so the potion shows inside
  // its glass.
  function isShell(m, rs) {
    if ((rs && rs.vertexAlpha) || (rs && rs.blend && !(rs.blend[0] === 'ONE' && rs.blend[1] === 'ZERO')) || !m.col || !m.col.length) return false;
    let rgb = 0, a = 0;
    for (let i = 0; i < m.col.length; i += 4) { rgb = Math.max(rgb, m.col[i], m.col[i + 1], m.col[i + 2]); a = Math.max(a, m.col[i + 3]); }
    return rgb === 0 && a < 255;
  }

  // makeCreature's GPU skinning: three.js's own skinning chunks (a mesh flagged isSkinnedMesh gets
  // them), with bindSkin's seam bones folded into the vertices. A seam bone is its bone's matrix M
  // after a move o, and M x (v + o) is the same place, so each influence's move rides on the vertex
  // (mwSeamX, Y, Z: the moves' x, y and z for influences 1-4; 0 for a plain bone) and the bone
  // texture holds only the skeleton's bones and the identity. The bind matrix is the identity.
  const SEAM_ATTRIBUTES = 'attribute vec4 mwSeamX;\nattribute vec4 mwSeamY;\nattribute vec4 mwSeamZ;\n';
  const SEAM_SKINNING = ['#ifdef USE_SKINNING',
    ' vec4 skinned = boneMatX * vec4( transformed + vec3( mwSeamX.x, mwSeamY.x, mwSeamZ.x ), 1.0 ) * skinWeight.x;',
    ' skinned += boneMatY * vec4( transformed + vec3( mwSeamX.y, mwSeamY.y, mwSeamZ.y ), 1.0 ) * skinWeight.y;',
    ' skinned += boneMatZ * vec4( transformed + vec3( mwSeamX.z, mwSeamY.z, mwSeamZ.z ), 1.0 ) * skinWeight.z;',
    ' skinned += boneMatW * vec4( transformed + vec3( mwSeamX.w, mwSeamY.w, mwSeamZ.w ), 1.0 ) * skinWeight.w;',
    ' transformed = skinned.xyz;', '#endif'].join('\n');

  // A character, monster or item part's material. m: the part (texture, colormap, col); rs: its
  // texture's render state; map: its texture; textureOf(name): another texture ('gloss:' + name for
  // a gloss map); skinned: for makeCreature (SEAM_SKINNING). The dye is the material's color,
  // userData.slot which one it takes (slotOf).
  function characterMaterial(T, m, rs, map, textureOf, skinned) {
    const op = rs && rs.op in OPS ? OPS[rs.op] : 0;
    // Reflective glass (potions: rs_useGlossMapSphereAdd, added onto what's behind): its texture
    // is a mostly black highlight map read by the way the surface faces (a sphere map), so the
    // glass is clear but for a faint tint of its color and the highlights.
    const glass = !!(rs && /sphereadd/i.test(rs.rs || '') && rs.blend && rs.blend[1] === 'ONE');
    // The vertex alpha counts only where the render state's alpha takes it (rs.vertexAlpha:
    // effects, alpha-blend); elsewhere the alpha is the texture's alone, so parts with low vertex
    // alpha (potion bottles and corks, tights, ghost costumes) still show. Not on shells (isShell).
    const shell = isShell(m, rs), texAlpha = !(rs && rs.vertexAlpha) && !shell;
    // The second stage: the material's gloss map, MODULATE4X, at Sphere coordinates (the view-space
    // normal) or Gloss ones (the world normal against the main light). Not on glass or shells.
    const gloss = !glass && !shell && rs && rs.op1 === 'MODULATE4X' && rs.gloss ? textureOf('gloss:' + rs.gloss) : null;
    if (gloss) { gloss.wrapS = gloss.wrapT = T.RepeatWrapping; }
    const glossMode = gloss ? (/sphere/i.test(rs.tc1) ? 1 : 2) : 0;
    // The walker's creatures (skinned): the atmosphere's Global color where the material takes it.
    const glb = !!(skinned && rs && rs.glbOvr);
    // The walker's creatures: Gloss coordinates against its main light's direction (WALKER_TOWARD).
    const sun = !!(skinned && glossMode === 2);
    const mat = new T.MeshLambertMaterial({ map, vertexColors: true, side: T.DoubleSide, alphaTest: 0.5 });
    mat.defines = { MW_OP: glass ? 6 : shell ? 7 : op };
    if (glossMode) mat.defines.MW_GLOSS = glossMode;
    if (glb) mat.defines.MW_GLB = 1;
    mat.customProgramCacheKey = () => 'mw' + (glass ? 6 : shell ? 7 : op) + (texAlpha ? 't' : '') + glossMode + (skinned ? 'k' : '') + (glb ? 'g' : '') + (sun ? 's' : '');
    // Shaded as the client shades these parts, with no lights (their materials don't receive
    // the main light, and ambient is 0): the diffuse is the vertex color (an emissive) times the
    // dye, (color + 1) / 512 as CRC_Mesh::ColorOverride has it; the first stage mixes in the
    // texture; the gloss stage scales the result by 4 x the gloss map (0x80 is neutral).
    mat.onBeforeCompile = (s) => {
      if (gloss) s.uniforms.mwGloss = { value: gloss };
      if (glb) s.uniforms.mwGlb = GLOBAL_TINT;
      if (sun) s.uniforms.mwToward = WALKER_TOWARD;
      if (skinned) s.vertexShader = SEAM_ATTRIBUTES + s.vertexShader.replace('#include <skinning_vertex>', SEAM_SKINNING);
      s.fragmentShader = (gloss ? 'uniform sampler2D mwGloss;\n' : '') + (glb ? 'uniform vec3 mwGlb;\n' : '') + (sun ? 'uniform vec3 mwToward;\n' : '') + s.fragmentShader;
      if (shell) {
        s.fragmentShader = s.fragmentShader.replace('#include <color_fragment>',
          '#if defined( USE_COLOR_ALPHA )\n diffuseColor.a *= max( vColor.a, 0.22 );\n#endif\nvec3 mwD = diffuseColor.rgb * 0.5;');
      } else {
        s.fragmentShader = s.fragmentShader.replace('#include <color_fragment>', [
          '#if defined( USE_COLOR_ALPHA )', ' vec3 mwV = vColor.rgb;' + (texAlpha ? '' : ' diffuseColor.a *= vColor.a;'),
          '#elif defined( USE_COLOR )', ' vec3 mwV = vColor;', '#else', ' vec3 mwV = vec3( 1.0 );', '#endif',
          'vec3 mwD = mwV * ( diffuseColor.rgb * 255.0 + 1.0 ) / 512.0;'].join('\n'));
      }
      // The stored normals as they are, as the game (D3D fixed function, cull none) uses them:
      // three.js turns the normal around on back faces.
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
          ' vec2 mwG = vec2( 0.0, 0.5 + 0.49 * dot( mwN, ' + (sun ? '-mwToward' : 'normalize( vec3( -0.5, -1.0, -0.559 ) )') + ' ) );',
          '#endif',
          ' mwC = clamp( 4.0 * texture2D( mwGloss, mwG ).rgb * mwC, 0.0, 1.0 );',
          '#endif',
          '#ifdef MW_GLB', ' mwC *= mwGlb;', '#endif',
          'outgoingLight = mwC;',
          '#include <opaque_fragment>'].join('\n'));
    };
    applyRS(T, mat, rs);
    if (shell) {
      mat.transparent = true;
      mat.blending = T.NormalBlending;
      mat.alphaTest = 0;
      mat.depthWrite = false;
    }
    mat.userData.slot = slotOf(m.colormap);
    return mat;
  }

  // ======================================================================================
  // The viewer
  // ======================================================================================

  const CSS = `
.mwv{display:flex;flex-direction:column;gap:8px;font:inherit;color:inherit;min-height:340px;height:100%}
.mwv-bar{display:flex;flex-wrap:wrap;gap:8px 14px;align-items:center;font-size:13px}
.mwv-bar label{display:inline-flex;gap:6px;align-items:center}
.mwv-bar select,.mwv-bar button{font:inherit;color:inherit;background:var(--panel,#fff);border:1px solid var(--line,#d0d4da);border-radius:6px;padding:3px 8px}
.mwv-bar button{cursor:pointer}
.mwv-dye{display:inline-flex;gap:4px;align-items:center}
.mwv-dye input[type=color]{width:30px;height:24px;padding:0;border:1px solid var(--line,#d0d4da);border-radius:4px;background:none;cursor:pointer}
.mwv-view{position:relative;flex:1;min-height:300px;border:1px solid var(--line,#d0d4da);border-radius:8px;overflow:hidden;background:var(--bg2,#eceef2)}
.mwv-view canvas{display:block;position:absolute;inset:0;width:100%;height:100%;cursor:grab}
.mwv-info{position:absolute;left:8px;bottom:6px;font-size:11px;color:var(--muted,#778);pointer-events:none}
.mwv-msg{position:absolute;inset:0;display:flex;flex-direction:column;gap:10px;align-items:center;justify-content:center;text-align:center;padding:20px;font-size:14px;line-height:1.5}
.mwv-msg p{margin:0;max-width:440px}
.mwv-msg small{color:var(--muted,#778)}
.mwv-msg button{font:inherit;cursor:pointer;padding:6px 14px;border-radius:8px;border:1px solid var(--accent,#4f6bed);background:var(--accent,#4f6bed);color:#fff}
.mwv-view canvas:focus{outline:none}
.mwv-view canvas:focus-visible{outline:2px solid var(--accent,#4f6bed);outline-offset:-2px}
.mwv-ico{width:16px;height:16px;flex:none;display:block}
.mwv-bar .mwv-fs{display:inline-flex;align-items:center;gap:5px}
.mwv-opts{position:absolute;left:12px;bottom:12px;z-index:2;display:flex;gap:8px;align-items:center;padding:4px 6px 4px 10px;border-radius:10px;border:1px solid var(--line,#d0d4da);background:color-mix(in srgb,var(--surface,#fff) 92%,transparent);font-size:12.5px;white-space:nowrap;max-width:calc(100% - 120px)}
.mwv-opts label{display:inline-flex;gap:6px;align-items:center}
.mwv-opts select,.mwv-opts button{font:inherit;color:inherit;background:var(--surface-2,#fff);border:1px solid var(--line,#d0d4da);border-radius:6px;padding:2px 8px;cursor:pointer}
.mwv-opts button:hover,.mwv-opts select:hover{border-color:var(--accent,#4f6bed)}
.mwv-opts .mwv-fs{display:inline-flex;align-items:center;gap:5px}
.mwv-view .mwv-info{bottom:54px;left:14px}
.mwv-full .mwv-hint{bottom:76px}
@media (max-width:560px){.mwv-opts .mwv-txt,.mwv-opts .mwv-fs span{display:none}.mwv-opts{max-width:none}}
.mwv-nav{position:absolute;right:12px;bottom:12px;z-index:2;display:flex;flex-direction:column;align-items:center;gap:6px}
.mwv-zoom{display:flex;flex-direction:column;border:1px solid var(--line,#d0d4da);border-radius:8px;overflow:hidden}
.mwv-pad{display:grid;grid-template-columns:repeat(3,28px);grid-template-rows:repeat(3,28px);gap:2px}
.mwv-nb{display:grid;place-items:center;width:28px;height:28px;padding:0;font:inherit;color:inherit;background:var(--panel,#fff);border:1px solid var(--line,#d0d4da);border-radius:6px;cursor:pointer}
.mwv-nb:hover{border-color:var(--accent,#4f6bed)}
.mwv-nb:focus-visible{outline:2px solid var(--accent,#4f6bed);outline-offset:1px}
.mwv-zoom .mwv-nb{border:0;border-radius:0}
.mwv-zoom .mwv-nb+.mwv-nb{border-top:1px solid var(--line,#d0d4da)}
.mwv-up{grid-area:1/2}.mwv-left{grid-area:2/1}.mwv-home{grid-area:2/2}.mwv-right{grid-area:2/3}.mwv-down{grid-area:3/2}
.mwv-hint{display:none;position:absolute;left:8px;bottom:26px;max-width:calc(100% - 130px);padding:4px 10px;border-radius:8px;background:rgba(0,0,0,.55);color:#fff;font-size:12px;line-height:1.4;pointer-events:none}
.mwv-full .mwv-hint{display:block}
.mwv-toast{position:absolute;left:50%;top:50%;transform:translate(-50%,-50%);max-width:80%;padding:8px 14px;border-radius:8px;background:rgba(0,0,0,.72);color:#fff;font-size:13px;text-align:center;pointer-events:none;opacity:0}
.mwv-toast.on{animation:mwv-toast 1.8s ease forwards}
@keyframes mwv-toast{0%{opacity:0}10%{opacity:1}75%{opacity:1}100%{opacity:0}}
.mwv.mwv-full{background:var(--bg,#fff);height:100%;min-height:0}
.mwv.mwv-full.mwv-css{position:fixed;inset:0;z-index:2147483000;width:auto;height:auto;margin:0}
.mwv.mwv-full .mwv-view{border:0;border-radius:0;min-height:0}
.mwv.mwv-full .mwv-nav{bottom:12px}
html.mwv-lock,html.mwv-lock body{overflow:hidden!important}
.mwv-lift{z-index:auto!important;transform:none!important;filter:none!important;backdrop-filter:none!important;contain:none!important;will-change:auto!important;isolation:auto!important}
`;
  // Line icons (24 x 24, stroked in the text color).
  const ICONS = {
    full: '<path d="M4 9V4h5M20 9V4h-5M4 15v5h5M20 15v5h-5"/>',
    unfull: '<path d="M9 4v5H4M15 4v5h5M9 20v-5H4M15 20v-5h5"/>',
    plus: '<path d="M12 5v14M5 12h14"/>',
    minus: '<path d="M5 12h14"/>',
    up: '<path d="m6 15 6-6 6 6"/>',
    down: '<path d="m6 9 6 6 6-6"/>',
    left: '<path d="m15 6-6 6 6 6"/>',
    right: '<path d="m9 6 6 6-6 6"/>',
    home: '<path d="M3 12a9 9 0 1 0 2.6-6.4L3 8"/><path d="M3 3v5h5"/>',
  };
  const icon = (name) => '<svg class="mwv-ico" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" ' +
    'stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' + ICONS[name] + '</svg>';
  function addStyle() {
    if (document.getElementById('mwv-style')) return;
    const s = document.createElement('style');
    s.id = 'mwv-style';
    s.textContent = CSS;
    document.head.appendChild(s);
  }
  const el = (tag, attrs, ...kids) => {
    const e = document.createElement(tag);
    Object.entries(attrs || {}).forEach(([k, v]) => (k === 'text' ? (e.textContent = v) : k.startsWith('on') ? (e[k] = v) : e.setAttribute(k, v)));
    kids.forEach((k) => e.append(k));
    return e;
  };

  const STAT_NAMES = { r: 'Right hand', lr: 'Left hand', e: 'Sheathed (right)', le: 'Sheathed (left)', x1: 'Hat', y1: 'Hat (second form)' };
  const statName = (s) => STAT_NAMES[s] || (/^f(\d+)$/.test(s) ? 'Face ' + s.slice(1) : /^h(\d+)$/.test(s) ? 'Hair ' + s.slice(1) : s);

  function open(container, itemId, options) {
    options = options || {};
    const id = String(parseInt(itemId, 10));
    return mount(container, options, {
      what: 'items',
      load: (packs) => convertItem(packs, id, options.row),
      missing: 'This item isn\'t in your game\'s files.',
      // Effect-only accessories (the acc_hack relics): every part is an effect anchor, left out.
      empty: (model) => (!model.variants.length ? 'This item has no 3D model.'
        : !model.variants.some((v) => v.meshes.some((m) => m.tris)) ? 'This item is only an effect in the game: it has no model to show.' : null),
      make: (T, model, ui) => new Viewer(T, model, ui, options),
    });
  }

  // A race (monster, NPC) on its skeleton. options: row (its race.xml attributes; else looked up in
  // window.GAME_DATA's db/race.xml, else the packs), colors (['#rrggbb' x3] body colors: the
  // client has none for monsters), skin, pose ('bind', 'StandFriendly01' (the default, when the
  // race has it), ...), yaw, pitch, zoom,
  // spin. Returns { close(), setDyes(colors) }.
  function openRace(container, raceId, options) {
    options = options || {};
    const id = String(parseInt(raceId, 10));
    return mount(container, options, {
      what: 'monsters',
      load: (packs) => convertRace(packs, id, options.row, options),
      missing: 'This monster isn\'t in your game\'s files.',
      empty: (model) => (!model.parts.some((p) => p.visible && p.tris) ? 'This monster has no 3D model.' : null),
      make: (T, model, ui, packs) => new RaceViewer(T, model, ui, options, packs),
    });
  }

  // A prop (tree, rock, herb patch, building): the first of classIds (db/propdb.xml ClassIDs, or
  // one) with a model (convertProp). options: colors (the prop's colors b1-b9 as 0xRRGGBB; the
  // 0x80 grey most placed props carry by default), yaw, pitch, zoom, spin. Returns { close() }.
  function openProp(container, classIds, options) {
    options = options || {};
    return mount(container, options, {
      what: 'props',
      load: (packs) => convertProp(packs, classIds),
      missing: 'This prop isn\'t in your game\'s files.',
      empty: (model) => (!model.meshes.some((m) => m.tris) ? 'This prop has no 3D model.' : null),
      make: (T, model, ui) => new PropViewer(T, model, ui, options),
    });
  }

  function mount(container, options, kind) {
    addStyle();
    const ui = {
      bar: el('div', { class: 'mwv-bar' }),
      view: el('div', { class: 'mwv-view' }),
      msg: el('div', { class: 'mwv-msg' }),
      info: el('div', { class: 'mwv-info' }),
    };
    const box = ui.box = el('div', { class: 'mwv' }, ui.bar, ui.view);
    ui.view.append(ui.msg, ui.info);
    container.innerHTML = '';
    container.append(box);
    let closed = false, viewer = null, retried = false;

    const say = (html, ...kids) => {
      ui.msg.style.display = '';
      ui.msg.innerHTML = '';
      if (html) ui.msg.append(el('p', null, ...[].concat(html)));
      kids.forEach((k) => ui.msg.append(k));
    };

    const explain = () => el('small', { text: 'The 3D view reads the model straight from your game\'s files on this computer. ' +
      'Nothing is uploaded or changed.' });

    async function begin() {
      if (!root.DecompressionStream) { say('Your browser can\'t show the 3D view. Use a current Chrome, Edge, Firefox or Safari.'); return; }
      say('Loading...');
      let state;
      try { state = await accessState(); } catch (e) { state = 'choose'; }
      if (closed) return;
      if (state === 'ready') return show();
      if (state === 'allow') {
        say('Your browser needs your OK to read the game\'s files again.',
          el('button', { text: 'Allow', onclick: () => act(allowKept) }), explain());
        return;
      }
      chooser();
    }

    function chooser(problem) {
      if (root.showDirectoryPicker) {
        say([problem ? problem + ' ' : '', 'To see ' + kind.what + ' in 3D, choose your Mabinogi folder (the one with Client.exe and the package folder) once. ' +
          'Your browser remembers it.'], el('button', { text: 'Choose your Mabinogi folder', onclick: () => act(chooseFolder) }), explain());
      } else {
        const input = el('input', { type: 'file', webkitdirectory: '', multiple: '' });
        input.onchange = () => act(() => usePackFiles(input.files).then(() => true, () => false));
        say([problem ? problem + ' ' : '', 'To see ' + kind.what + ' in 3D, choose the package folder inside your Mabinogi folder. ' +
          'Your browser may say it\'s uploading the files; they stay on this computer.'], input, explain());
      }
    }

    async function act(fn) {
      let ok = false;
      try { ok = await fn(); } catch (e) { if (e && e.name === 'AbortError') return; }
      if (closed) return;
      if (ok) show();
      else chooser('That folder has no package folder with .pack files.');
    }

    async function show() {
      say('Reading the game\'s files...');
      try {
        const [packs, T] = await Promise.all([packsPromise, ensureThree()]);
        const model = await kind.load(packs);
        if (closed) return;
        if (!model) { say(isHosted(packs) ? 'This model isn\'t in this copy of the wiki.' : kind.missing); return; }
        const empty = kind.empty(model);
        if (empty) { say(empty); return; }
        ui.msg.style.display = 'none';
        viewer = kind.make(T, model, ui, packs);
      } catch (e) {
        if (root.console) console.error('[MabiWikiViewer]', e);
        if (e && e.name === 'NotReadableError' && !retried) { retried = true; packsPromise = null; return begin(); } // a patch replaced the packs
        if (!closed) say('The 3D view couldn\'t be shown: ' + (e && e.message ? e.message : e));
      }
    }

    begin();
    return {
      close() { closed = true; if (viewer) viewer.dispose(); box.remove(); },
      setDyes(dyes) { if (viewer) viewer.setDyes(dyes); },
    };
  }

  // ---------- frame rate ----------
  // The 3D views (these and region3d.js's walker) draw at most the reader's chosen number of frames a
  // second, kept in this browser: 60 by default, smooth and easy on the graphics card on fast
  // screens. 0 is "Monitor rate": a frame every time the screen refreshes, which is as often as a
  // browser ever draws (165 a second on a 165 Hz screen), so it's never truly uncapped.
  const FPS_KEY = 'wiki-3d-fps';
  const FPS_CHOICES = [[30, '30 fps'], [60, '60 fps'], [0, 'Monitor rate']];
  const fpsPickers = new Set();
  let fpsCap = (() => {
    try {
      const v = localStorage.getItem(FPS_KEY);
      if (v != null && FPS_CHOICES.some((c) => String(c[0]) === v)) return +v;
    } catch (e) { /* no storage (a private window): the default */ }
    return 60;
  })();
  const frameRate = {
    get: () => fpsCap,
    set(v) {
      fpsCap = +v;
      try { localStorage.setItem(FPS_KEY, String(fpsCap)); } catch (e) { /* kept for this visit only */ }
      fpsPickers.forEach((sel) => { sel.value = fpsCap; });
    },
    // A "Frame rate" picker for a view's toolbar, kept in step with the other open views'. Call
    // release() when the view closes.
    picker() {
      const sel = el('select', { title: '30 or 60 frames a second spare the graphics card; Monitor rate draws as often as your monitor refreshes' });
      FPS_CHOICES.forEach(([v, label]) => sel.add(new Option(label, v)));
      sel.value = fpsCap;
      sel.onchange = () => frameRate.set(sel.value);
      fpsPickers.add(sel);
      return { label: el('label', null, el('span', { class: 'mwv-txt' }, 'Frame rate'), sel), release: () => fpsPickers.delete(sel) };
    },
    // Calls draw(seconds since the last drawn frame, 0 the first time) at most at the chosen rate,
    // until stop(). Frames are kept to a steady cadence (each due one interval after the last was
    // due), so 60 on a 165 Hz screen averages 60 instead of rounding down to every third refresh;
    // 1 ms of slack lets a frame that comes a hair early count.
    loop(draw) {
      let id = 0, due = -1, prev = -1, stopped = false;
      const tick = (t) => {
        if (stopped) return;
        id = requestAnimationFrame(tick);
        const gap = fpsCap ? 1000 / fpsCap : 0;
        if (gap && due >= 0 && t < due - 1) return;
        // Fell behind (the tab was hidden, a slow frame): start the cadence again from now.
        due = gap && due >= 0 && t - due < gap ? due + gap : t + gap;
        const dt = prev < 0 ? 0 : Math.min(0.1, (t - prev) / 1000);
        prev = t;
        draw(dt);
      };
      id = requestAnimationFrame(tick);
      return { stop() { stopped = true; cancelAnimationFrame(id); } };
    },
  };

  class Viewer {
    constructor(T, model, ui, opts) {
      this.T = T; this.model = model; this.ui = ui; this.opts = opts;
      this.textures = new Map();
      this.defaults = model.dyes.map((d) => d.rgb || '#c0c0c0');
      this.dyes = (opts.dyes || []).length ? [0, 1, 2].map((i) => opts.dyes[i] || this.defaults[i]) : this.defaults.slice();
      const dark = document.documentElement.dataset.theme === 'dark' ||
        (document.documentElement.dataset.theme !== 'light' && matchMedia('(prefers-color-scheme: dark)').matches);

      // Colors are worked out in gamma space, like the game's fixed-function D3D9: no conversions.
      const r = this.renderer = new T.WebGLRenderer({ antialias: true, preserveDrawingBuffer: true });
      r.outputColorSpace = 'srgb-linear';
      r.setPixelRatio(Math.min(2, root.devicePixelRatio || 1));
      ui.view.insertBefore(r.domElement, ui.view.firstChild);
      this.scene = new T.Scene();
      this.scene.background = new T.Color().setRGB(...(dark ? [0.11, 0.13, 0.17] : [0.92, 0.93, 0.95]));
      this.camera = new T.PerspectiveCamera(35, 1, 1, 20000);
      this.controls = new T.OrbitControls(this.camera, r.domElement);
      this.controls.enableDamping = true;
      this.scene.add(new T.HemisphereLight(0xffffff, 0x8c8c8c, 1.9));
      const sun = new T.DirectionalLight(0xffffff, 1.4); sun.position.set(300, 500, 400); this.scene.add(sun);
      const back = new T.DirectionalLight(0xffffff, 0.45); back.position.set(-300, 200, -400); this.scene.add(back);

      this.fxGroup = null;
      this.fxEmitters = [];
      this.uvScrolls = [];
      this.buildBar();
      this.addViewControls();
      this.resizeObserver = new ResizeObserver(() => this.resize());
      this.resizeObserver.observe(ui.view);
      this.resize();
      this.build(true);
      // Nothing is drawn while the view is scrolled out of sight (the page keeps it running).
      this.onScreen = true;
      this.visibility = new IntersectionObserver((seen) => { this.onScreen = seen[seen.length - 1].isIntersecting; });
      this.visibility.observe(ui.view);
      // "Turn" spins the model 0.6 radians a second (a turn in about 10 seconds), whatever the frame rate.
      this.frames = frameRate.loop((dt) => {
        if (!this.onScreen) return;
        if (this.spin && this.spin.checked && this.root) this.root.rotation.y += 0.6 * dt;
        this.controls.update();
        this.clampTarget();
        if ((!this.fxChk || this.fxChk.checked) && (this.fxEmitters.length || this.uvScrolls.length)) {
          this.updateEffects(dt);
        }
        this.renderer.render(this.scene, this.camera);
      });
    }

    // The view controls over OrbitControls (drag rotates, right/Shift-drag and two fingers move,
    // wheel and pinch zoom): a Full screen button at the end of the toolbar; zoom, move and reset
    // buttons in the view's corner; keys on the focused canvas (arrows move, Shift for bigger
    // steps, + and - zoom, 0 resets, F full screen). The wheel zooms in full screen; inline only
    // once the model has been clicked (until the pointer leaves the view) or with Ctrl held, so
    // scrolling the page past the viewer still scrolls the page; a plain wheel there shows a hint.
    addViewControls() {
      const { ui } = this, c = this.renderer.domElement, ctl = this.controls;
      const touch = !!(root.matchMedia && matchMedia('(pointer: coarse)').matches);
      c.tabIndex = 0;
      c.setAttribute('aria-label', '3D model: drag to rotate, right-drag to move, wheel to zoom. ' +
        'Arrow keys move, + and - zoom, 0 resets the view, F is full screen.');
      this.full = null;
      this.fsBtn = el('button', { type: 'button', class: 'mwv-fs' });
      this.fsBtn.onclick = () => this.setFull(!this.full);
      this.fsLabel();
      // The view's own settings sit in its bottom-left corner, apart from the model's in the toolbar
      // (buildBar), so neither runs onto a second line.
      this.fps = frameRate.picker();
      ui.view.append(el('div', { class: 'mwv-opts', role: 'group', 'aria-label': 'View settings' }, this.fps.label, this.fsBtn));
      const btn = (cls, label, name, fn) => {
        const b = el('button', { type: 'button', class: 'mwv-nb mwv-' + cls, title: label, 'aria-label': label });
        b.innerHTML = icon(name);
        b.onclick = fn;
        return b;
      };
      const step = 0.1;
      ui.view.append(
        el('div', { class: 'mwv-nav', role: 'group', 'aria-label': 'View controls' },
          el('div', { class: 'mwv-zoom' }, btn('in', 'Zoom in', 'plus', () => this.zoomBy(0.8)), btn('out', 'Zoom out', 'minus', () => this.zoomBy(1.25))),
          el('div', { class: 'mwv-pad' },
            btn('up', 'Move the view up', 'up', () => this.panBy(0, step)),
            btn('left', 'Move the view left', 'left', () => this.panBy(-step, 0)),
            btn('home', 'Reset the view', 'home', () => this.resetView()),
            btn('right', 'Move the view right', 'right', () => this.panBy(step, 0)),
            btn('down', 'Move the view down', 'down', () => this.panBy(0, -step)))),
        el('div', { class: 'mwv-hint', 'aria-hidden': 'true', text: touch ? 'Drag to rotate · Two fingers to move · Pinch to zoom'
          : 'Drag to rotate · Right-drag to move · Wheel to zoom · Esc to leave' }),
        this.toast = el('div', { class: 'mwv-toast', 'aria-hidden': 'true', text: 'Hold Ctrl and scroll to zoom, or click the model first' }));
      this.toast.addEventListener('animationend', () => this.toast.classList.remove('on'));

      this.engaged = false;
      c.addEventListener('pointerdown', () => { this.engaged = true; ctl.enableZoom = true; c.focus({ preventScroll: true }); });
      c.addEventListener('blur', () => { this.engaged = false; });
      ui.view.addEventListener('pointerleave', () => { this.engaged = false; });
      // Before OrbitControls' own wheel listener on the canvas: it zooms (and stops the page
      // scrolling) only while enableZoom is on.
      ui.view.addEventListener('wheel', (e) => {
        const ok = !!this.full || this.engaged || e.ctrlKey || e.metaKey;
        ctl.enableZoom = ok;
        if (!ok && e.target === c && !this.toast.classList.contains('on')) this.toast.classList.add('on');
      }, { capture: true, passive: true });
      c.addEventListener('keydown', (e) => {
        if (e.altKey || e.ctrlKey || e.metaKey) return;
        const k = e.key, s = e.shiftKey ? 0.25 : 0.08;
        if (k === 'ArrowUp') this.panBy(0, s);
        else if (k === 'ArrowDown') this.panBy(0, -s);
        else if (k === 'ArrowLeft') this.panBy(-s, 0);
        else if (k === 'ArrowRight') this.panBy(s, 0);
        else if (k === '+' || k === '=') this.zoomBy(0.8);
        else if (k === '-' || k === '_') this.zoomBy(1.25);
        else if (k === '0' || k === 'Home') this.resetView();
        else if (k === 'f' || k === 'F') this.setFull(!this.full);
        else return;
        e.preventDefault();
      });
      // The browser's full screen ends on its own (Esc, F11): follow it.
      this.onFsChange = () => {
        const fs = document.fullscreenElement || document.webkitFullscreenElement;
        if (fs === ui.box) { if (this.full) { this.full = 'api'; this.cssFull(false); } }
        else if (this.full === 'api') this.setFull(false);
      };
      document.addEventListener('fullscreenchange', this.onFsChange);
      document.addEventListener('webkitfullscreenchange', this.onFsChange);
      this.onFsKey = (e) => { if (e.key === 'Escape' && this.full === 'css') { e.preventDefault(); this.setFull(false); } };
    }

    fsLabel() {
      const on = !!this.full, b = this.fsBtn;
      b.innerHTML = icon(on ? 'unfull' : 'full') + '<span>' + (on ? 'Exit full screen' : 'Full screen') + '</span>';
      b.setAttribute('aria-pressed', on ? 'true' : 'false');
      b.title = on ? 'Exit full screen (Esc)' : 'Full screen';
    }

    // Full screen: the browser's (Fullscreen API on the viewer) where it's allowed, else the viewer
    // as a fixed layer over the whole window (the game's own browser, iframes, headless).
    setFull(on) {
      if (!!on === !!this.full) return;
      const box = this.ui.box, d = document;
      if (on) {
        this.full = 'pending';
        box.classList.add('mwv-full');
        const req = box.requestFullscreen || box.webkitRequestFullscreen;
        let p = null;
        if (req && d.fullscreenEnabled !== false) { try { p = req.call(box); } catch (e) { p = null; } }
        if (p && p.then) p.then(null, () => { if (this.full === 'pending') this.cssFull(true); });
        else if ((d.fullscreenElement || d.webkitFullscreenElement) !== box) this.cssFull(true);
      } else {
        const api = this.full === 'api';
        this.full = null;
        this.cssFull(false);
        box.classList.remove('mwv-full');
        if (api && (d.fullscreenElement || d.webkitFullscreenElement) === box) {
          const p = (d.exitFullscreen || d.webkitExitFullscreen).call(d);
          if (p && p.catch) p.catch(() => {});
        }
      }
      this.fsLabel();
    }

    // The fixed-layer full screen: page scroll locked, Esc leaves, and the viewer's ancestors lose
    // what would trap a fixed layer under the page (stacking contexts, transforms).
    cssFull(on) {
      const box = this.ui.box;
      if (on) this.full = 'css';
      box.classList.toggle('mwv-css', on);
      document.documentElement.classList.toggle('mwv-lock', on);
      for (let a = box.parentElement; a && a !== document.body; a = a.parentElement) a.classList.toggle('mwv-lift', on);
      if (on) document.addEventListener('keydown', this.onFsKey, true);
      else document.removeEventListener('keydown', this.onFsKey, true);
    }

    // Moves the camera and its target across the screen by fractions of the view's height (up and
    // right positive), kept near the model (clampTarget).
    panBy(fx, fy) {
      const T = this.T, cam = this.camera, ctl = this.controls;
      cam.updateMatrix();
      const h = 2 * cam.position.distanceTo(ctl.target) * Math.tan(cam.fov * Math.PI / 360);
      const d = new T.Vector3().setFromMatrixColumn(cam.matrix, 0).multiplyScalar(fx * h)
        .add(new T.Vector3().setFromMatrixColumn(cam.matrix, 1).multiplyScalar(fy * h));
      ctl.target.add(d);
      cam.position.add(d);
      this.clampTarget();
      ctl.update();
    }

    // Moves the camera toward (k < 1) or away from the target, within the controls' distances.
    zoomBy(k) {
      const cam = this.camera, ctl = this.controls;
      const off = cam.position.clone().sub(ctl.target);
      off.setLength(Math.min(ctl.maxDistance, Math.max(ctl.minDistance, off.length() * k)));
      cam.position.copy(ctl.target).add(off);
      ctl.update();
    }

    resetView() { if (this.root) this.frameCamera(this.root); }

    // The target stays inside the model's box (a quarter of its size around it), the camera moving
    // with it, so panning can't lose the model.
    clampTarget() {
      if (!this.bounds) return;
      const t = this.controls.target, c = this.bounds.clampPoint(t, this.clampTmp || (this.clampTmp = new this.T.Vector3()));
      if (c.equals(t)) return;
      this.camera.position.add(c.sub(t));
      t.add(c);
    }

    buildBar() {
      const { model, ui, opts } = this;
      ui.bar.innerHTML = '';
      this.variantSel = el('select');
      model.variants.forEach((v, i) => this.variantSel.add(new Option(v.label, i)));
      this.variantSel.value = Math.min(model.variants.length - 1, +opts.variant || 0);
      this.statSel = el('select');
      this.sizeSel = el('select');
      this.variantSel.onchange = () => { this.fillStats(); this.build(true); };
      this.statSel.onchange = () => this.build(false);
      this.sizeSel.onchange = () => this.build(false);
      this.dyeBox = el('span', { class: 'mwv-dye-box' });
      this.spin = el('input', { type: 'checkbox' });
      if (opts.spin) this.spin.checked = true;
      this.fxChk = el('input', { type: 'checkbox', checked: true });
      this.fxChk.onchange = () => { if (this.fxGroup) this.fxGroup.visible = this.fxChk.checked; };
      this.fxLabel = el('label', { title: 'Show item particle & glow effects' }, this.fxChk, 'FX');
      const hasAnyFx = (model.variants || []).some((v) => (v.effects && v.effects.length) || (v.uvScrolls && v.uvScrolls.length));
      this.fxLabel.style.display = hasAnyFx ? '' : 'none';
      ui.bar.append(el('label', null, 'Model ', this.variantSel), this.statLabel = el('label', null, 'Pose ', this.statSel),
        this.sizeLabel = el('label', null, 'Size ', this.sizeSel), this.dyeBox, el('label', null, this.spin, 'Turn'), this.fxLabel);
      if (model.variants.length < 2) this.variantSel.parentNode.style.display = 'none';
      this.fillStats(opts.stat);
    }

    // The pose picker: "As worn" (the game's states for it: below) and each of the model's own
    // states alone; the size picker for gloves and shoes made in sizes (s with nothing else worn).
    fillStats(want) {
      const v = this.variant();
      const keys = [...new Set(v.meshes.map((m) => m.key1).filter((s) => s && !/^(fist|palm)|^(un)?cover$/.test(s)))];
      const sel = this.statSel;
      sel.innerHTML = '';
      sel.add(new Option('As worn', ''));
      keys.forEach((s) => sel.add(new Option(statName(s), s)));
      this.statLabel.style.display = keys.length ? '' : 'none';
      sel.value = want && keys.includes(want) ? want : '';
      const sizes = ['s', 'm', 'l'].filter((s) => v.meshes.some((m) => m.key2 === s));
      this.sizeSel.innerHTML = '';
      sizes.forEach((s) => this.sizeSel.add(new Option({ s: 'Small', m: 'Medium', l: 'Large' }[s], s)));
      this.sizeLabel.style.display = sizes.length > 1 ? '' : 'none';
      if (sizes.length) this.sizeSel.value = sizes[0];
    }

    // The states the game links for this model: hands open (fists for giants); as worn, the head
    // row of the item's App_WearType, a held tool in the right hand (else the left, else sheathed)
    // and a robe's hood down; or the one state picked.
    states(v) {
      const giant = /giant/i.test(v.field || v.label || ''), keys = new Set(v.meshes.map((m) => m.key1));
      const hands = giant ? ['fistl', 'fistr'] : ['palml', 'palmr'];
      const pick = this.statSel.value;
      if (pick) return [pick, 'uncover', ...hands];
      const tool = ['r', 'lr', 'e', 'le'].find((s) => keys.has(s));
      return [...headStates(this.model.wearType), 'uncover', ...hands].concat(tool ? [tool] : []);
    }

    variant() { return this.model.variants[+this.variantSel.value] || this.model.variants[0]; }

    // Dye pickers for the slots the shown model uses.
    fillDyes(visible) {
      const used = new Map();
      visible.forEach((m) => {
        // Hair takes the hair item's color 1, so it's dye 1 here.
        const s = slotOf(m.colormap) === 'hair' ? 1 : slotOf(m.colormap);
        if (typeof s === 'number' && s > 0) { if (!used.has(s)) used.set(s, new Set()); used.get(s).add(m.bone); }
      });
      const box = this.dyeBox;
      box.innerHTML = '';
      this.pickers = {};
      [...used.keys()].sort().forEach((s) => {
        const input = el('input', { type: 'color', value: this.dyes[s - 1], title: 'Dye ' + s + ': ' + [...used.get(s)].join(', ') });
        input.oninput = () => { this.dyes[s - 1] = input.value; this.applyDyes(); };
        this.pickers[s] = input;
        box.append(el('span', { class: 'mwv-dye' }, 'Dye ' + s, input), ' ');
      });
      if (used.size) {
        box.append(el('button', { type: 'button', text: 'Reset', title: 'The item\'s own colors',
          onclick: () => { this.setDyes(this.defaults); } }));
      }
    }

    setDyes(dyes) {
      [0, 1, 2].forEach((i) => { if (dyes && dyes[i]) this.dyes[i] = dyes[i]; });
      Object.entries(this.pickers || {}).forEach(([s, input]) => { input.value = this.dyes[s - 1]; });
      this.applyDyes();
    }

    applyDyes() {
      if (!this.root) return;
      this.root.traverse((o) => {
        if (!o.isMesh || !o.material || o.material.userData.slot === undefined || !o.material.color) return;
        const s = o.material.userData.slot;
        const hex = typeof s === 'number' && s > 0 ? this.dyes[s - 1] : s === 'hair' ? this.dyes[0] : FIXED[s];
        o.material.color.setRGB(...hexRgb(hex));
      });
    }

    // A texture as the client samples it (characterTexture).
    texture(name) {
      const img = this.model.textures[name];
      if (!img) return null;
      if (!this.textures.has(name)) this.textures.set(name, characterTexture(this.T, img, this.model.texinfo[name]));
      return this.textures.get(name);
    }

    material(m) {
      const info = this.model.texinfo[m.texture];
      return characterMaterial(this.T, m, info && info.rs, this.texture(m.texture), (name) => this.texture(name));
    }

    build(frame) {
      const T = this.T;
      if (this.root) {
        this.scene.remove(this.root);
        this.root.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      }
      const v = this.variant();
      const root = this.root = new T.Group();
      root.scale.set(1, 1, -1); // D3D left-handed -> three.js right-handed (mirror Z)
      // The parts the game links for those states and size; a model none of whose subgroups
      // match shows its first.
      let show = pickSubgroups(v.meshes, this.states(v), this.sizeSel.value || '');
      if (!show.some(Boolean)) {
        const first = Math.min(...v.meshes.map((m) => (m.sub >= 0 ? m.sub : Infinity)));
        show = v.meshes.map((m) => m.sub === first || (first === Infinity && !m.key1));
      }
      const visible = v.meshes.filter((m, i) => show[i]);
      let tris = 0;
      visible.forEach((m) => {
        if (!m.tris) return;
        const g = new T.BufferGeometry();
        g.setAttribute('position', new T.BufferAttribute(m.pos, 3));
        g.setAttribute('normal', new T.BufferAttribute(m.nrm, 3));
        g.setAttribute('uv', new T.BufferAttribute(m.uv, 2));
        g.setAttribute('color', new T.BufferAttribute(m.col, 4, true));
        g.setIndex(new T.BufferAttribute(m.idx, 1));
        const o = new T.Mesh(g, this.material(m));
        o.name = m.name;
        root.add(o);
        tris += m.tris;
      });
      this.scene.add(root);
      this.buildEffects(v, visible);
      this.fillDyes(visible);
      this.applyDyes();
      const hasFx = this.fxEmitters.length > 0 || this.uvScrolls.length > 0;
      if (this.fxLabel) this.fxLabel.style.display = hasFx ? '' : 'none';
      this.ui.info.textContent = tris ? visible.length + ' parts, ' + tris + ' triangles' + hiddenNote(v.hidden)
        : hasFx ? 'Effect-only model (' + this.fxEmitters.length + ' emitter layers)'
        : 'Nothing to show for this model: in the game it is only an effect.';
      if (frame) this.frameCamera(root);
    }

    buildEffects(v, visible) {
      const T = this.T;
      this.fxEmitters = [];
      this.uvScrolls = [];
      this.fxGroup = new T.Group();
      this.fxGroup.visible = !this.fxChk || this.fxChk.checked;
      if (this.root) this.root.add(this.fxGroup);
      if (!v) return;

      if (v.uvScrolls && v.uvScrolls.length) {
        for (const uv of v.uvScrolls) {
          for (const [k, tex] of this.textures) {
            if (k.toLowerCase() === uv.name) {
              tex.wrapS = T.RepeatWrapping; tex.wrapT = T.RepeatWrapping; tex.needsUpdate = true;
              this.uvScrolls.push({ tex, uSpeed: uv.uSpeed, vSpeed: uv.vSpeed });
            }
          }
        }
      }

      if (!v.effects || !v.effects.length) return;
      // Filter hand effects (HandtoolR / HandtoolL) to whichever hand(s) are currently visible!
      const visBones = new Set((visible || []).map((m) => boneName(m.bone || '')));
      const hasHandVis = visBones.has('handtoolr') || visBones.has('handtooll');
      const activeFx = v.effects.filter((eff) => {
        if (hasHandVis && (eff.boneKey === 'handtoolr' || eff.boneKey === 'handtooll')) {
          return visBones.has(eff.boneKey);
        }
        return true;
      });
      if (!activeFx.length) return;

      const MAX_P = 96;
      const vs = 'attribute vec4 aColor;\nvarying vec2 vUv;\nvarying vec4 vColor;\nvoid main(){vUv=uv;vColor=aColor;gl_Position=projectionMatrix*modelViewMatrix*vec4(position,1.0);}';
      const fsAdd = 'uniform sampler2D uMap;\nvarying vec2 vUv;\nvarying vec4 vColor;\nvoid main(){vec4 t=texture2D(uMap,vUv);gl_FragColor=vec4(t.rgb*vColor.rgb*vColor.a,1.0);}';
      const fsAlpha = 'uniform sampler2D uMap;\nvarying vec2 vUv;\nvarying vec4 vColor;\nvoid main(){vec4 t=texture2D(uMap,vUv);gl_FragColor=vec4(t.rgb*vColor.rgb,t.a*vColor.a);}';

      // Per Renderer2.dll (0x100d9b18 / 0x10123029), <meshdesc> effects attach to the matching CRC_Mesh's
      // transform (BoneWorld * part.minor, or unturn * part.minor for dropped items), not raw BoneWorld.
      const partMatByBone = new Map();
      for (const m of (visible || [])) {
        const bk = boneName(m.bone || '');
        if (!bk || !m.worldMat) continue;
        if (!partMatByBone.has(bk) || m.part === 0) partMatByBone.set(bk, m.worldMat);
      }

      for (const eff of activeFx) {
        const parentMat = partMatByBone.get(eff.boneKey) || eff.mat || IDENTITY;
        for (const layer of eff.def.layers) {
          const tex = this.texture(layer.tex.name);
          if (!tex) continue;
          const info = this.model.texinfo[layer.tex.name];
          const rsName = (info && info.rs && info.rs.rs) ? info.rs.rs.toLowerCase() : '';
          const isSub = rsName.includes('sub') || layer.tex.name.includes('subtract');
          const isAlpha = !isSub && (rsName.includes('alphablend') || layer.tex.name.includes('_alpha'));
          const isNoZ = rsName.includes('noz') || layer.tex.name.includes('noz');
          const segCount = layer.kind === 'beam' && eff.def.shape.points ? Math.max(1, eff.def.shape.points.length - 1) : 1;
          const cap = layer.kind === 'particle' ? MAX_P : segCount;
          const posArr = new Float32Array(cap * 12), uvArr = new Float32Array(cap * 8), colArr = new Float32Array(cap * 16);
          const idxArr = new Uint16Array(cap * 6);
          for (let i = 0; i < cap; i++) {
            const o = i * 6, q = i * 4;
            idxArr[o] = q; idxArr[o + 1] = q + 1; idxArr[o + 2] = q + 2;
            idxArr[o + 3] = q; idxArr[o + 4] = q + 2; idxArr[o + 5] = q + 3;
          }
          const geom = new T.BufferGeometry();
          const posAttr = new T.BufferAttribute(posArr, 3); posAttr.setUsage(T.DynamicDrawUsage);
          const uvAttr = new T.BufferAttribute(uvArr, 2); uvAttr.setUsage(T.DynamicDrawUsage);
          const colAttr = new T.BufferAttribute(colArr, 4); colAttr.setUsage(T.DynamicDrawUsage);
          geom.setAttribute('position', posAttr); geom.setAttribute('uv', uvAttr); geom.setAttribute('aColor', colAttr);
          geom.setIndex(new T.BufferAttribute(idxArr, 1));
          geom.setDrawRange(0, 0);
          const matOpts = {
            uniforms: { uMap: { value: tex } }, vertexShader: vs, fragmentShader: isAlpha ? fsAlpha : fsAdd,
            transparent: true, depthWrite: false, depthTest: !isNoZ, side: T.DoubleSide,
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
          mesh.frustumCulled = false; mesh.renderOrder = isSub ? 3 : isAlpha ? 4 : 5;
          this.fxGroup.add(mesh);
          this.fxEmitters.push({
            mat: parentMat, offset: eff.offset, rotMat: eff.rotMat || [1, 0, 0, 0, 1, 0, 0, 0, 1],
            def: eff.def, layer, cap, geom, posAttr, uvAttr, colAttr, posArr, uvArr, colArr,
            particles: [], spawnAcc: 0, bbAngle: (layer.angle.base || 0) * Math.PI / 180, elapsed: 0,
          });
        }
      }
      for (let i = 0; i < 15; i++) this.updateEffects(0.1);
    }

    updateEffects(dtSec) {
      if (!this.root) return;
      const dt = Math.min(0.1, Math.max(0.001, dtSec));
      for (let i = 0; i < this.uvScrolls.length; i++) {
        const u = this.uvScrolls[i];
        u.tex.offset.x = (u.tex.offset.x + u.uSpeed * dt) % 1;
        u.tex.offset.y = (u.tex.offset.y + u.vSpeed * dt) % 1;
      }
      if (!this.fxEmitters.length) return;
      const me = this.camera.matrixWorld.elements, ry = this.root.rotation.y || 0;
      const cr = Math.cos(-ry), sr = Math.sin(-ry);
      const toLocal = (wx, wy, wz) => [wx * cr + wz * sr, wy, -(-wx * sr + wz * cr)];
      const camR = toLocal(me[0], me[1], me[2]), camU = toLocal(me[4], me[5], me[6]);
      const camPos = toLocal(me[12], me[13], me[14]);
      const shapePt = [0, 0, 0], rgba = [1, 1, 1, 1];

      for (let ei = 0; ei < this.fxEmitters.length; ei++) {
        const em = this.fxEmitters[ei], W = em.mat, R = em.rotMat, layer = em.layer, tex = layer.tex;
        const ox = em.offset[0] + em.def.moveOffset[0], oy = em.offset[1] + em.def.moveOffset[1], oz = em.offset[2] + em.def.moveOffset[2];
        const ax = W[0] * ox + W[1] * oy + W[2] * oz + W[3];
        const ay = W[4] * ox + W[5] * oy + W[6] * oz + W[7];
        const az = W[8] * ox + W[9] * oy + W[10] * oz + W[11];
        em.elapsed += dt;
        const tMs = em.elapsed * 1000;

        if (layer.kind === 'beam') {
          const pts = (em.def.shape.points && em.def.shape.points.length >= 2) ? em.def.shape.points : [[0, 0, 0], [0, 50, 0]];
          let sz = layer.size.base || 24;
          if (layer.sizeCurve && layer.sizeCurve.length > 1) {
            const dur = layer.sizeCurve[layer.sizeCurve.length - 1].t;
            sz = fxEvalFloat(layer.sizeCurve, layer.sizeRepeat && dur > 0 ? (tMs % dur) : tMs, sz);
          }
          const hw = Math.max(0.5, Math.abs(sz) * 0.5);
          if (layer.colorCurve && layer.colorCurve.length > 1) {
            const dur = layer.colorCurve[layer.colorCurve.length - 1].t;
            fxEvalColor(layer.colorCurve, layer.colorRepeat && dur > 0 ? (tMs % dur) : tMs, rgba);
          } else {
            rgba[0] = layer.baseColor[0]; rgba[1] = layer.baseColor[1]; rgba[2] = layer.baseColor[2]; rgba[3] = layer.baseColor[3];
          }
          let u0 = tex.u0, v0 = tex.v0, du = tex.du, dv = tex.dv;
          if (tex.mode === 'dyn' && tex.fps > 0) {
            const tot = tex.cols * tex.rows, fi = Math.floor(em.elapsed * tex.fps * tot) % tot;
            u0 = tex.u0 + (fi % tex.cols) * du; v0 = tex.v0 + Math.floor(fi / tex.cols) * dv;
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
            pArr[vp] = prev[0] - sx; pArr[vp + 1] = prev[1] - sy; pArr[vp + 2] = prev[2] - sz2;
            pArr[vp + 3] = next[0] - sx; pArr[vp + 4] = next[1] - sy; pArr[vp + 5] = next[2] - sz2;
            pArr[vp + 6] = next[0] + sx; pArr[vp + 7] = next[1] + sy; pArr[vp + 8] = next[2] + sz2;
            pArr[vp + 9] = prev[0] + sx; pArr[vp + 10] = prev[1] + sy; pArr[vp + 11] = prev[2] + sz2;
            const vu = si * 8;
            uArr[vu] = u0; uArr[vu + 1] = v0 + dv; uArr[vu + 2] = u0 + du; uArr[vu + 3] = v0 + dv;
            uArr[vu + 4] = u0 + du; uArr[vu + 5] = v0; uArr[vu + 6] = u0; uArr[vu + 7] = v0;
            const vc = si * 16;
            for (let k = 0; k < 4; k++) { cArr[vc + k * 4] = rgba[0]; cArr[vc + k * 4 + 1] = rgba[1]; cArr[vc + k * 4 + 2] = rgba[2]; cArr[vc + k * 4 + 3] = rgba[3]; }
            prev = next;
          }
          em.geom.setDrawRange(0, nSeg * 6); em.posAttr.needsUpdate = true; em.uvAttr.needsUpdate = true; em.colAttr.needsUpdate = true;
          continue;
        }

        if (layer.kind === 'billboard') {
          em.bbAngle += (layer.spin.base || 0) * 0.45 * dt;
          let sz = layer.size.base || 24;
          if (layer.sizeCurve && layer.sizeCurve.length > 1) {
            const dur = layer.sizeCurve[layer.sizeCurve.length - 1].t;
            sz = fxEvalFloat(layer.sizeCurve, layer.sizeRepeat && dur > 0 ? (tMs % dur) : tMs, sz);
          }
          const hs = Math.max(1, Math.abs(sz) * 0.5), ca = Math.cos(em.bbAngle), sa = Math.sin(em.bbAngle);
          const rx = (camR[0] * ca + camU[0] * sa) * hs, ry2 = (camR[1] * ca + camU[1] * sa) * hs, rz = (camR[2] * ca + camU[2] * sa) * hs;
          const ux = (-camR[0] * sa + camU[0] * ca) * hs, uy = (-camR[1] * sa + camU[1] * ca) * hs, uz = (-camR[2] * sa + camU[2] * ca) * hs;
          const p = em.posArr, u = em.uvArr, c = em.colArr;
          p[0] = ax - rx - ux; p[1] = ay - ry2 - uy; p[2] = az - rz - uz;
          p[3] = ax + rx - ux; p[4] = ay + ry2 - uy; p[5] = az + rz - uz;
          p[6] = ax + rx + ux; p[7] = ay + ry2 + uy; p[8] = az + rz + uz;
          p[9] = ax - rx + ux; p[10] = ay - ry2 + uy; p[11] = az - rz + uz;
          let u0 = tex.u0, v0 = tex.v0, du = tex.du, dv = tex.dv;
          if (tex.mode === 'dyn' && tex.fps > 0) {
            const tot = tex.cols * tex.rows, fi = Math.floor(em.elapsed * tex.fps * tot) % tot;
            u0 = tex.u0 + (fi % tex.cols) * du; v0 = tex.v0 + Math.floor(fi / tex.cols) * dv;
          }
          u[0] = u0; u[1] = v0 + dv; u[2] = u0 + du; u[3] = v0 + dv; u[4] = u0 + du; u[5] = v0; u[6] = u0; u[7] = v0;
          if (layer.colorCurve && layer.colorCurve.length > 1) {
            const dur = layer.colorCurve[layer.colorCurve.length - 1].t;
            fxEvalColor(layer.colorCurve, layer.colorRepeat && dur > 0 ? (tMs % dur) : tMs, rgba);
          } else {
            rgba[0] = layer.baseColor[0]; rgba[1] = layer.baseColor[1]; rgba[2] = layer.baseColor[2]; rgba[3] = layer.baseColor[3];
          }
          for (let k = 0; k < 4; k++) { c[k * 4] = rgba[0]; c[k * 4 + 1] = rgba[1]; c[k * 4 + 2] = rgba[2]; c[k * 4 + 3] = rgba[3]; }
          em.geom.setDrawRange(0, 6); em.posAttr.needsUpdate = true; em.uvAttr.needsUpdate = true; em.colAttr.needsUpdate = true;
          continue;
        }

        const rate = Math.max(0.5, Math.min(60, Math.abs(layer.rate.base || 6)));
        em.spawnAcc += rate * dt;
        while (em.spawnAcc >= 1 && em.particles.length < em.cap) {
          em.spawnAcc -= 1;
          fxSampleShape(em.def.shape, shapePt);
          const rx0 = R[0] * shapePt[0] + R[1] * shapePt[1] + R[2] * shapePt[2];
          const ry0 = R[3] * shapePt[0] + R[4] * shapePt[1] + R[5] * shapePt[2];
          const rz0 = R[6] * shapePt[0] + R[7] * shapePt[1] + R[8] * shapePt[2];
          const sx = W[0] * rx0 + W[1] * ry0 + W[2] * rz0;
          const sy = W[4] * rx0 + W[5] * ry0 + W[6] * rz0;
          const sz = W[8] * rx0 + W[9] * ry0 + W[10] * rz0;
          const lifeSec = Math.max(0.15, Math.min(6, Math.abs(fxSampleCtrl(layer.life) || 1200) / 1000));
          const spd = Math.abs(fxSampleCtrl(layer.speed) || 0), phi = Math.random() * Math.PI * 2;
          const elev = (Math.random() - 0.5) * Math.PI * Math.min(1, Math.max(0.15, (em.def.emRange || 180) / 180));
          em.particles.push({
            x: ax + sx, y: ay + sy, z: az + sz,
            vx: Math.cos(phi) * Math.cos(elev) * spd, vy: Math.sin(elev) * spd, vz: Math.sin(phi) * Math.cos(elev) * spd,
            age: 0, life: lifeSec, size: Math.max(1, Math.abs(fxSampleCtrl(layer.size) || 8)),
            angle: (fxSampleCtrl(layer.angle) || 0) * Math.PI / 180, spin: (fxSampleCtrl(layer.spin) || 0) * 0.5,
            frame0: tex.randomFrame ? Math.floor(Math.random() * (tex.cols * tex.rows)) : 0,
          });
        }
        if (em.spawnAcc > 4) em.spawnAcc = 0;

        const grav = (layer.gravityScale || 0) * -28, pArr = em.posArr, uArr = em.uvArr, cArr = em.colArr;
        const px = layer.pivot ? layer.pivot[0] : 0.5, py = layer.pivot ? layer.pivot[1] : 0.5;
        const asp = tex.aspect || 1;
        let active = 0;
        for (let pi = em.particles.length - 1; pi >= 0; pi--) {
          const pt = em.particles[pi];
          pt.age += dt;
          if (pt.age >= pt.life) { em.particles.splice(pi, 1); continue; }
          pt.vy += grav * dt; pt.x += pt.vx * dt; pt.y += pt.vy * dt; pt.z += pt.vz * dt; pt.angle += pt.spin * dt;
          const tN = pt.age / pt.life, wSz = Math.max(0.8, pt.size * Math.max(0.05, fxEvalFloat(layer.sizeOverLife, tN, 1)));
          const hSz = wSz * asp;
          if (layer.colorOverLife) {
            fxEvalColor(layer.colorOverLife, tN, rgba);
            rgba[0] *= layer.baseColor[0]; rgba[1] *= layer.baseColor[1]; rgba[2] *= layer.baseColor[2]; rgba[3] *= layer.baseColor[3];
          } else {
            const fade = tN < 0.15 ? tN / 0.15 : tN > 0.75 ? (1 - tN) / 0.25 : 1;
            rgba[0] = layer.baseColor[0]; rgba[1] = layer.baseColor[1]; rgba[2] = layer.baseColor[2]; rgba[3] = layer.baseColor[3] * fade;
          }
          const ca = Math.cos(pt.angle), sa = Math.sin(pt.angle);
          const rx = camR[0] * ca + camU[0] * sa, ry2 = camR[1] * ca + camU[1] * sa, rz = camR[2] * ca + camU[2] * sa;
          const ux = -camR[0] * sa + camU[0] * ca, uy = -camR[1] * sa + camU[1] * ca, uz = -camR[2] * sa + camU[2] * ca;
          const x0 = -px * wSz, x1 = (1 - px) * wSz, y0 = -py * hSz, y1 = (1 - py) * hSz;
          const vp = active * 12;
          pArr[vp] = pt.x + rx * x0 + ux * y0; pArr[vp + 1] = pt.y + ry2 * x0 + uy * y0; pArr[vp + 2] = pt.z + rz * x0 + uz * y0;
          pArr[vp + 3] = pt.x + rx * x1 + ux * y0; pArr[vp + 4] = pt.y + ry2 * x1 + uy * y0; pArr[vp + 5] = pt.z + rz * x1 + uz * y0;
          pArr[vp + 6] = pt.x + rx * x1 + ux * y1; pArr[vp + 7] = pt.y + ry2 * x1 + uy * y1; pArr[vp + 8] = pt.z + rz * x1 + uz * y1;
          pArr[vp + 9] = pt.x + rx * x0 + ux * y1; pArr[vp + 10] = pt.y + ry2 * x0 + uy * y1; pArr[vp + 11] = pt.z + rz * x0 + uz * y1;
          let u0 = tex.u0, v0 = tex.v0, du = tex.du, dv = tex.dv;
          if (tex.mode === 'dyn') {
            const tot = tex.cols * tex.rows, fi = tex.fps > 0 ? (pt.frame0 + Math.floor(pt.age * tex.fps * tot)) % tot : (pt.frame0 % tot);
            u0 = tex.u0 + (fi % tex.cols) * du; v0 = tex.v0 + Math.floor(fi / tex.cols) * dv;
          }
          const vu = active * 8;
          uArr[vu] = u0; uArr[vu + 1] = v0 + dv; uArr[vu + 2] = u0 + du; uArr[vu + 3] = v0 + dv;
          uArr[vu + 4] = u0 + du; uArr[vu + 5] = v0; uArr[vu + 6] = u0; uArr[vu + 7] = v0;
          const vc = active * 16;
          for (let k = 0; k < 4; k++) { cArr[vc + k * 4] = rgba[0]; cArr[vc + k * 4 + 1] = rgba[1]; cArr[vc + k * 4 + 2] = rgba[2]; cArr[vc + k * 4 + 3] = rgba[3]; }
          active++;
        }
        em.geom.setDrawRange(0, active * 6); em.posAttr.needsUpdate = true; em.uvAttr.needsUpdate = true; em.colAttr.needsUpdate = true;
      }
    }

    // Points the camera at the model: yaw/pitch from the options, the model fitting the view.
    frameCamera(root) {
      const T = this.T;
      const prevFx = this.fxGroup ? this.fxGroup.visible : false;
      if (this.fxGroup) this.fxGroup.visible = false;
      root.updateMatrixWorld(true);
      const o = this.opts, cam = this.camera;
      const box3 = new T.Box3().setFromObject(root), size = box3.getSize(new T.Vector3()), c = box3.getCenter(new T.Vector3());
      if (this.fxGroup) this.fxGroup.visible = prevFx;
      const r = Math.max(size.x, size.y, size.z) || 50;
      const yaw = (o.yaw != null ? +o.yaw : 35) * Math.PI / 180, pitch = (o.pitch != null ? +o.pitch : 15) * Math.PI / 180;
      const dist = (o.zoom ? +o.zoom : 1) * r / Math.tan(cam.fov * Math.PI / 360) * 0.75;
      cam.position.set(c.x + dist * Math.sin(yaw) * Math.cos(pitch), c.y + dist * Math.sin(pitch), c.z + dist * Math.cos(yaw) * Math.cos(pitch));
      cam.near = r / 100; cam.far = r * 100; cam.updateProjectionMatrix();
      this.bounds = box3.clone().expandByScalar(r * 0.25);
      this.controls.target.copy(c); this.controls.minDistance = r * 0.15; this.controls.maxDistance = r * 8; this.controls.update();
    }

    // On every size change of the view (the page's layout, full screen on and off), at the
    // screen's current pixel ratio (it changes when the window moves to another screen).
    resize() {
      const w = this.ui.view.clientWidth, h = this.ui.view.clientHeight;
      if (!w || !h) return;
      const ratio = Math.min(2, root.devicePixelRatio || 1);
      if (this.renderer.getPixelRatio() !== ratio) this.renderer.setPixelRatio(ratio);
      this.renderer.setSize(w, h, false);
      this.camera.aspect = w / h;
      this.camera.updateProjectionMatrix();
    }

    dispose() {
      this.setFull(false);
      document.removeEventListener('fullscreenchange', this.onFsChange);
      document.removeEventListener('webkitfullscreenchange', this.onFsChange);
      this.frames.stop();
      this.fps.release();
      this.visibility.disconnect();
      this.resizeObserver.disconnect();
      this.controls.dispose();
      if (this.root) this.root.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      this.textures.forEach((t) => t.dispose());
      this.renderer.dispose();
    }
  }

  // A race: its own mesh plus what it wears, on its skeleton, in the bind pose or the first frame
  // of one of its animations. Color pickers for the body's colors (and skin) that its mesh uses.
  class RaceViewer extends Viewer {
    constructor(T, model, ui, opts, packs) {
      // Standing by default where the race has it: in the bind pose held weapons sit off the hand
      // (the ogres' hammers, Skeith's), and alternate bodies all show (the mini ghosts).
      opts = { ...opts, pose: opts.pose || 'StandFriendly01' };
      model.skinDefault = model.skin;
      model.poses = [{ element: 'bind', label: 'Bind pose', path: null }];
      super(T, model, ui, opts);
      this.packs = packs;
      // The poses need db/motion.xml (read once, then kept in IndexedDB): after the first frame.
      racePoses(packs, model).then((poses) => {
        if (this.disposed || !poses.length) return;
        model.poses.push(...poses);
        this.fillPoses();
        if (opts.pose !== 'bind' && poses.some((p) => p.element === opts.pose)) { this.poseSel.value = opts.pose; this.setPose(true); }
      }).catch((e) => root.console && console.warn('[MabiWikiViewer] poses', e));
    }

    buildBar() {
      const { ui, opts } = this;
      ui.bar.innerHTML = '';
      this.mats = null;
      this.poseSel = el('select');
      // A new pose can change the model's shape (wings spread or folded): frame it again.
      this.poseSel.onchange = () => this.setPose(true);
      this.dyeBox = el('span', { class: 'mwv-dye-box' });
      this.spin = el('input', { type: 'checkbox' });
      if (opts.spin) this.spin.checked = true;
      ui.bar.append(this.poseLabel = el('label', null, 'Pose ', this.poseSel), this.dyeBox, el('label', null, this.spin, 'Turn'));
      this.fillPoses();
    }

    fillPoses() {
      const sel = this.poseSel, v = sel.value;
      sel.innerHTML = '';
      this.model.poses.forEach((p) => sel.add(new Option(p.label, p.element)));
      sel.value = v || 'bind';
      this.poseLabel.style.display = this.model.poses.length > 1 ? '' : 'none';
    }

    async setPose(reframe) {
      const pose = this.model.poses.find((p) => p.element === this.poseSel.value);
      const mats = await loadPose(this.packs, this.model, pose);
      if (this.disposed) return;
      this.mats = mats;
      this.build(false);
      if (reframe === true) this.frameCamera(this.root);
    }

    // Pickers for the body's colors 1-3 and skin, as far as the race's own mesh uses them.
    fillDyes() {
      const used = new Set();
      this.model.parts.forEach((p) => {
        if (p.group !== 0 || !p.visible) return;
        const s = slotOf(p.colormap);
        if ((typeof s === 'number' && s > 0) || s === 'skin') used.add(s);
      });
      const box = this.dyeBox;
      box.innerHTML = '';
      this.pickers = {};
      if (this.skinValue == null) this.skinValue = this.opts.skin || this.model.skin;
      const slots = [...used].sort((a, b) => (a === 'skin') - (b === 'skin') || a - b);
      slots.forEach((s) => {
        const value = s === 'skin' ? this.skinValue : this.dyes[s - 1];
        const input = el('input', { type: 'color', value, title: s === 'skin' ? 'Skin color' : 'Body color ' + s });
        input.oninput = () => { if (s === 'skin') this.skinValue = input.value; else this.dyes[s - 1] = input.value; this.applyDyes(); };
        this.pickers[s] = input;
        box.append(el('span', { class: 'mwv-dye' }, s === 'skin' ? 'Skin' : 'Color ' + s, input), ' ');
      });
      if (slots.length) {
        box.append(el('button', { type: 'button', text: 'Reset', title: this.model.colorSource === 'none' ? 'The texture as it is (the game sets monster colors itself)' : 'The default colors',
          onclick: () => { this.skinValue = this.model.skinDefault; this.setDyes(this.defaults); } }));
      }
    }

    setDyes(dyes) {
      [0, 1, 2].forEach((i) => { if (dyes && dyes[i]) this.dyes[i] = dyes[i]; });
      Object.entries(this.pickers || {}).forEach(([s, input]) => { input.value = s === 'skin' ? this.skinValue : this.dyes[s - 1]; });
      this.applyDyes();
    }

    applyDyes() {
      if (!this.root) return;
      const groups = this.model.groups;
      this.root.traverse((o) => {
        if (!o.isMesh) return;
        const { slot, group } = o.material.userData;
        let hex;
        if (slot === 'skin') hex = this.skinValue;
        else if (slot === 'hair') hex = this.model.hair;
        else if (typeof slot === 'number' && slot > 0) hex = group === 0 ? this.dyes[slot - 1] : groups[group].colors[slot - 1];
        else hex = FIXED[0];
        o.material.color.setRGB(...hexRgb(hex));
      });
    }

    build(frame) {
      const T = this.T;
      if (this.root) {
        this.scene.remove(this.root);
        this.root.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      }
      const root = this.root = new T.Group();
      root.scale.set(1, 1, -1); // D3D left-handed -> three.js right-handed (mirror Z)
      let tris = 0, parts = 0;
      // A pose hides parts by sending their bones far off (the mini ghosts' spare bodies go
      // thousands of units away): parts that end up over 10 model sizes from the bind-pose model
      // aren't drawn, so they can't shrink the view to a speck.
      const far = this.mats ? this.bindBox() : null;
      const all = poseModel(this.model, this.mats);
      this.model.parts.forEach((m, pi) => {
        if (!m.visible || !m.tris) return;
        const posed = all[pi];
        if (far) {
          let x = 0, y = 0, z = 0;
          for (let i = 0; i < posed.pos.length; i += 3) { x += posed.pos[i]; y += posed.pos[i + 1]; z += posed.pos[i + 2]; }
          const k = posed.pos.length / 3;
          if (Math.hypot(x / k - far.c[0], y / k - far.c[1], z / k - far.c[2]) > far.r * 10) return;
        }
        const g = new T.BufferGeometry();
        g.setAttribute('position', new T.BufferAttribute(posed.pos, 3));
        g.setAttribute('normal', new T.BufferAttribute(posed.nrm, 3));
        g.setAttribute('uv', new T.BufferAttribute(m.uv, 2));
        g.setAttribute('color', new T.BufferAttribute(m.col, 4, true));
        g.setIndex(new T.BufferAttribute(m.idx, 1));
        const mat = this.material(m);
        mat.userData.group = m.group;
        const o = new T.Mesh(g, mat);
        o.name = m.name;
        root.add(o);
        tris += m.tris; parts++;
      });
      this.scene.add(root);
      if (frame) this.fillDyes();
      this.applyDyes();
      this.ui.info.textContent = parts + ' parts, ' + tris + ' triangles' + hiddenNote(this.model.hidden);
      if (frame) this.frameCamera(root);
    }

    // The visible parts' centre and size in the bind pose (kept).
    bindBox() {
      if (this.bindBoxCache) return this.bindBoxCache;
      const lo = [Infinity, Infinity, Infinity], hi = [-Infinity, -Infinity, -Infinity];
      for (const m of this.model.parts) {
        if (!m.visible || !m.tris) continue;
        for (let i = 0; i < m.pos.length; i += 3) for (let k = 0; k < 3; k++) { lo[k] = Math.min(lo[k], m.pos[i + k]); hi[k] = Math.max(hi[k], m.pos[i + k]); }
      }
      const r = Math.max(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]);
      return (this.bindBoxCache = Number.isFinite(r) ? { c: [0, 1, 2].map((k) => (lo[k] + hi[k]) / 2), r: Math.max(r, 1) } : null);
    }

    dispose() { this.disposed = true; super.dispose(); }
  }

  // A prop, drawn as region3d.js's walker draws it (propMaterial; one placement, at the prop's
  // colors). No dyes; Turn in the toolbar. Standing props are framed a little wider than items (a
  // well's or a tree's base comes nearer the camera than its middle); flat ones (herb patches, ore
  // spots, farm plots) are seen more from above, so they don't show edge on, and closer.
  class PropViewer extends Viewer {
    constructor(T, model, ui, opts) {
      const lo = [Infinity, Infinity, Infinity], hi = [-Infinity, -Infinity, -Infinity];
      for (const m of model.meshes) for (let i = 0; i < m.pos.length; i += 3) for (let k = 0; k < 3; k++) { lo[k] = Math.min(lo[k], m.pos[i + k]); hi[k] = Math.max(hi[k], m.pos[i + k]); }
      const flat = hi[1] - lo[1] < 0.35 * Math.max(hi[0] - lo[0], hi[2] - lo[2]);
      opts = { ...opts, pitch: opts.pitch != null ? opts.pitch : flat ? 40 : 18, zoom: opts.zoom != null ? opts.zoom : flat ? 0.85 : 1.2 };
      super(T, model, ui, opts);
    }

    buildBar() {
      const { ui, opts } = this;
      ui.bar.innerHTML = '';
      this.spin = el('input', { type: 'checkbox' });
      if (opts.spin) this.spin.checked = true;
      ui.bar.append(el('label', null, this.spin, 'Turn'));
    }

    fillDyes() {}
    setDyes() {}
    applyDyes() {}

    // Mipmapped, as in the walker: props' textures tile, and a tree seen whole shrinks its leaves.
    texture(name) {
      const T = this.T, img = this.model.textures[name];
      if (!img) return null;
      if (!this.textures.has(name)) {
        const t = new T.DataTexture(img.px, img.w, img.h);
        t.wrapS = t.wrapT = T.RepeatWrapping;
        t.magFilter = T.LinearFilter; t.minFilter = T.LinearMipmapLinearFilter; t.generateMipmaps = true;
        t.anisotropy = Math.min(8, this.renderer.capabilities.getMaxAnisotropy());
        t.flipY = false;
        t.needsUpdate = true;
        this.textures.set(name, t);
      }
      return this.textures.get(name);
    }

    build(frame) {
      const T = this.T, model = this.model;
      if (this.root) {
        this.scene.remove(this.root);
        this.root.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      }
      const root = this.root = new T.Group();
      root.scale.set(1, 1, -1); // D3D left-handed -> three.js right-handed (mirror Z)
      const colors = this.opts.colors || Array(9).fill(0x808080);
      let tris = 0, parts = 0;
      for (const m of model.meshes) {
        if (!m.tris) continue;
        const g = new T.BufferGeometry();
        g.setAttribute('position', new T.BufferAttribute(m.pos, 3));
        g.setAttribute('normal', new T.BufferAttribute(m.nrm, 3));
        g.setAttribute('uv', new T.BufferAttribute(m.uv, 2));
        g.setAttribute('color', new T.BufferAttribute(m.col, 4, true));
        g.setIndex(new T.BufferAttribute(m.idx, 1));
        const info = model.texinfo[m.texture], rs = info && info.rs;
        const { mat, unlit } = propMaterial(T, rs, this.texture(m.texture), rs && rs.gloss ? this.texture('gloss:' + rs.gloss) : null, m.alpha);
        // One placement (an instanced mesh, as the walker's), so the prop's color reaches the part
        // the way it does there (the instance color).
        const o = new T.InstancedMesh(g, mat, 1);
        o.setMatrixAt(0, new T.Matrix4());
        if (unlit) o.instanceColor = new T.InstancedBufferAttribute(Float32Array.from(partColor(m.colormap, colors)), 3);
        o.computeBoundingBox();
        o.computeBoundingSphere();
        o.name = m.name;
        root.add(o);
        tris += m.tris; parts++;
      }
      this.scene.add(root);
      this.ui.info.textContent = parts + ' parts, ' + tris + ' triangles' + hiddenNote(model.hidden);
      if (frame) this.frameCamera(root);
    }
  }

  // D3D9 render state (material/_define) -> three.js material settings.
  function applyRS(T, mat, rs) {
    if (!rs) return;
    const F = { ZERO: T.ZeroFactor, ONE: T.OneFactor, SRCCOLOR: T.SrcColorFactor, INVSRCCOLOR: T.OneMinusSrcColorFactor,
      SRCALPHA: T.SrcAlphaFactor, INVSRCALPHA: T.OneMinusSrcAlphaFactor, DESTALPHA: T.DstAlphaFactor,
      INVDESTALPHA: T.OneMinusDstAlphaFactor, DESTCOLOR: T.DstColorFactor, INVDESTCOLOR: T.OneMinusDstColorFactor };
    const OP = { ADD: T.AddEquation, SUBTRACT: T.SubtractEquation, REVSUBTRACT: T.ReverseSubtractEquation, MIN: T.MinEquation, MAX: T.MaxEquation };
    if (rs.blend && !(rs.blend[0] === 'ONE' && rs.blend[1] === 'ZERO')) {
      mat.transparent = true;
      mat.blending = T.CustomBlending;
      mat.blendSrc = F[rs.blend[0]] ?? T.SrcAlphaFactor;
      mat.blendDst = F[rs.blend[1]] ?? T.OneMinusSrcAlphaFactor;
      mat.blendEquation = OP[rs.blend[2]] ?? T.AddEquation;
    }
    mat.depthWrite = rs.zwrite;
    mat.depthTest = rs.ztest;
    mat.alphaTest = rs.alphatest != null ? rs.alphatest : 0;
    // Additive (dest ONE: potion glass, glows) mustn't hide what's behind it.
    if (mat.transparent && mat.blendDst === T.OneFactor) mat.depthWrite = false;
  }

  // ======================================================================================
  // Creatures: many animated NPCs and monsters (region3d.js's walker)
  // ======================================================================================
  // makeCreature(T, packs, spec) -> Promise of { object, update(ms), dispose(), height, radius }, or
  // of null when the race isn't in the game's files or has nothing to draw.
  //   spec: { race (race.xml ID), equipment ([{ id, pocket, colors: [color | null x3] }]: what it
  //   wears instead of its race's FirstCreateStript items, as an NPC is dressed; null or left out:
  //   the script's, as a monster is), skin (a color), hair (the pocket 4 item's color 1; or { id,
  //   color } to add the hair item too), proportions ({ height, fatness, upper, lower } as npc.xml's
  //   <scale> writes them), face ({ item, skinIndex, eyeType, eyeColor, mouthType } as npc.xml's
  //   <face> writes them: the face item, palette numbers and styles; the skin is skinIndex's palette
  //   color unless skin is given), skinIndex and eyeColor (palette numbers without a face: a
  //   monster's color option), colors ([color x3]: the body's colors), motion (the idle: an .ani
  //   under gfx/char/, its extension left out or not, as an NPC's SetDefaultMotion names it; else
  //   the race's own), phase (ms into the idle) }. Each may be null or left out. An item's figure is
  //   ignored (robes show their hood down, as RaceViewer). A color: '#rrggbb', the hex npc.xml writes
  //   ('5E3E48'; it leaves out leading zeros: '4B600', and '0' is black), or a number 0xRRGGBB; null
  //   in an item's colors is the item's own default.
  //   object: a THREE.Object3D in the game's own space (x, height, y: put it under a group scaled
  //   (1, 1, -1)), standing on its origin with its front toward -y. For a creature at (x, y) on ground
  //   of height h facing dir (radians: npc.xml's dir, the angle the server sends as its direction,
  //   atan2 of the way it looks), set position (x, h, y) and rotation.y = -(dir + PI / 2) (the client's
  //   turn for a facing, Renderer2 FUN_100a801c; props turn the same way). Leave its scale and its
  //   children alone.
  //   update(ms): advances the idle by ms (whole ms count, the rest is carried); the pose itself is
  //   worked out when the renderer draws the creature, at most once a frame and only after the clock
  //   moved, so hidden, culled or rarely updated creatures cost next to nothing.
  //   height, radius: how tall it stands above its feet and how far it reaches across the ground from
  //   its middle, in its bind pose with its proportions, game units (100 = 1 m).
  // Creatures of one look (the same spec but for phase) share their geometry; all looks share the
  // parsed model files, the textures and the materials (so the shader programs); each creature has
  // only its animator and its bone texture.

  // A color as a look gives it (see makeCreature) -> '#rrggbb', or null.
  function lookColor(v) {
    if (v == null || v === '') return null;
    if (typeof v === 'number') return Number.isFinite(v) ? '#' + ((v >>> 0) & 0xffffff).toString(16).padStart(6, '0') : null;
    const m = /^#?([0-9a-f]{1,8})$/i.exec(String(v).trim());
    return m ? '#' + (parseInt(m[1], 16) & 0xffffff).toString(16).padStart(6, '0') : null;
  }

  // A look's key: specs with the same key draw the same.
  function lookKey(s) {
    const num = (v) => (v == null || v === '' ? null : +v), f = s.face, p = s.proportions, h = s.hair;
    return JSON.stringify([String(s.race), s.equipment ? s.equipment.map((it) => [String(it.id), +it.pocket, [0, 1, 2].map((i) => lookColor((it.colors || [])[i]))]) : null,
      lookColor(s.skin), h && typeof h === 'object' ? [String(h.id), lookColor(h.color)] : lookColor(h),
      p ? [+p.height, +p.fatness, +p.upper, +p.lower, p.uniform ? 1 : 0] : null, f ? [f.item != null ? f.item : f.id, f.skinIndex, f.eyeType, f.eyeColor, f.mouthType].map(num) : null,
      s.colors ? s.colors.map(lookColor) : null, s.motion ? String(s.motion).toLowerCase() : null, num(s.skinIndex), num(s.eyeColor)]);
  }

  // A spec as convertRace's options: the equipment replaces the script's (the face item first, the
  // hair's color in), the face as faceLook gives it, the skin from the face's palette number (or the
  // spec's own skinIndex: a monster's color option). A spec with only eyeColor (a monster's) gets
  // that eye color and no eye or mouth frame.
  async function lookOptions(packs, spec) {
    const o = { cache: true, colors: spec.colors ? spec.colors.map(lookColor) : null, skin: lookColor(spec.skin) };
    let items = spec.equipment ? spec.equipment.map((it) => ({ id: String(it.id), pocket: +it.pocket, colors: [0, 1, 2].map((i) => lookColor((it.colors || [])[i])) })) : null;
    const f = spec.face || (spec.eyeColor != null ? { eyeColor: spec.eyeColor } : null), hair = spec.hair;
    if (f) {
      const item = String(f.item != null ? f.item : f.id != null ? f.id : '');
      if (/^\d+$/.test(item) && +item) (items = items || []).unshift({ id: item, pocket: 3, colors: [null, null, null] });
      o.face = await faceLook(packs, f);
    }
    const skinIndex = f && f.skinIndex != null ? f.skinIndex : spec.skinIndex;
    if (!o.skin && skinIndex != null) o.skin = (await sysPalette(packs)).get(+skinIndex) || null;
    if (hair && typeof hair === 'object') { if (hair.id != null) (items = items || []).push({ id: String(hair.id), pocket: 4, colors: [lookColor(hair.color), null, null] }); }
    else if (lookColor(hair) && items) for (const it of items) if (it.pocket === 4) it.colors[0] = lookColor(hair);
    if (items) { o.equipment = items; o.equipmentMode = 'replace'; }
    if (spec.proportions) o.proportions = spec.proportions;
    return o;
  }

  // A look without three.js: { model (convertRace's), skin (bindSkin's), clip (parseAnimation's idle,
  // or null), clipPath, drawn (skin.parts drawn), runs, scale (the height factor), height, radius,
  // sphere ([x, y, z, r]: holds the model in its idle, before scale) }, or null.
  // Drawn: a pose that sends parts far off (the mini ghosts' spare bodies go thousands of units away,
  // as in RaceViewer) leaves out those over 10 model sizes from the bind pose in the idle's first frame.
  // Runs: the drawn parts by material ({ key: texture, dye and shell, part (the first), dye, rs, blended,
  // parts }); opaque ones gather every part of their material, blended ones only parts in a row (they
  // are drawn in the parts' order).
  async function creatureLook(packs, spec) {
    const model = await convertRace(packs, String(spec.race), null, await lookOptions(packs, spec));
    if (!model) return null;
    const bones = model.bones, shape = model.bodyShape;
    const shaped = shape ? model.parts.map((p) => scaleBodyPart(p, bodyPartScale(bones, p.boneIndex, shape))) : model.parts;
    const skin = bindSkin(shaped, bones.length, model.parts);
    if (!skin.parts.length) return null;
    const clipPath = await idlePath(packs, model, spec.motion);
    const clip = clipPath ? await packs.once('clip:' + clipPath, async () => parseAnimation(await packs.read(clipPath))) : null;
    const box = (list) => {
      const lo = [Infinity, Infinity, Infinity], hi = [-Infinity, -Infinity, -Infinity];
      for (const a of list) for (let i = 0; i < a.length; i += 3) for (let k = 0; k < 3; k++) { lo[k] = Math.min(lo[k], a[i + k]); hi[k] = Math.max(hi[k], a[i + k]); }
      return { lo, hi, c: [0, 1, 2].map((k) => (lo[k] + hi[k]) / 2), r: Math.max(1, hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]) };
    };
    let drawn = skin.parts;
    if (clip) {
      const a = new ClipAnimator(bones);
      a.play(clip, true);
      a.evaluate();
      const posed = skinPositions(skin, skinMatrices(skin, boneMatrices(bones, a.locals))), far = box(skin.parts.map((s) => s.position));
      drawn = skin.parts.filter((s, i) => {
        const q = posed[i].position, n = q.length / 3, c = [0, 0, 0];
        for (let v = 0; v < q.length; v += 3) for (let k = 0; k < 3; k++) c[k] += q[v + k] / n;
        return Math.hypot(c[0] - far.c[0], c[1] - far.c[1], c[2] - far.c[2]) <= far.r * 10;
      });
      if (!drawn.length) drawn = skin.parts;
    }
    const runs = [], byKey = new Map();
    for (const s of drawn) {
      const p = model.parts[s.partIndex], info = model.texinfo[p.texture], rs = info && info.rs;
      const dye = partDye(model, p), shell = isShell(p, rs), blended = shell || !!(rs && rs.blend && !(rs.blend[0] === 'ONE' && rs.blend[1] === 'ZERO'));
      const key = p.texture + '|' + dye + '|' + (shell ? 'shell' : '');
      const last = runs[runs.length - 1];
      let run = blended ? (last && last.key === key ? last : null) : byKey.get(key);
      if (!run) {
        runs.push(run = { key, part: p, dye, rs, blended, parts: [] });
        if (!blended) byKey.set(key, run);
      }
      run.parts.push(s);
    }
    // How it stands: its height and reach (before the height factor here), and a sphere around its
    // middle half again as big as its bind pose, for the idle's movements.
    const b = box(drawn.map((s) => s.position)), scale = shape ? shape.height : 1;
    let reach = 0, sphere = 0;
    for (const s of drawn) {
      const q = s.position;
      for (let v = 0; v < q.length; v += 3) {
        reach = Math.max(reach, Math.hypot(q[v], q[v + 2]));
        sphere = Math.max(sphere, Math.hypot(q[v] - b.c[0], q[v + 1] - b.c[1], q[v + 2] - b.c[2]));
      }
    }
    return { model, skin, clip, clipPath, drawn, runs, scale, height: Math.max(0, b.hi[1]) * scale, radius: reach * scale, sphere: [...b.c, sphere * 1.5] };
  }

  // A run's parts merged into one mesh's vertex arrays: position, normal (the skin's bind ones), uv
  // (faceUv's), color (RGBA bytes), skinIndex and skinWeight (4 a vertex: the skeleton's bones, the
  // identity at boneCount; a seam bone becomes its bone and its move goes in seamX, seamY, seamZ:
  // SEAM_SKINNING), and index (the triangles, 32-bit past 65,535 vertices).
  function mergeRun(look, run) {
    const { model, skin } = look, boneCount = model.bones.length;
    let nv = 0, ni = 0;
    for (const s of run.parts) { nv += s.position.length / 3; ni += model.parts[s.partIndex].idx.length; }
    const out = { position: new Float32Array(nv * 3), normal: new Float32Array(nv * 3), uv: new Float32Array(nv * 2), color: new Uint8Array(nv * 4),
      skinIndex: new Uint16Array(nv * 4), skinWeight: new Float32Array(nv * 4), seamX: new Float32Array(nv * 4), seamY: new Float32Array(nv * 4),
      seamZ: new Float32Array(nv * 4), index: nv > 65535 ? new Uint32Array(ni) : new Uint16Array(ni) };
    let v0 = 0, i0 = 0;
    for (const s of run.parts) {
      const p = model.parts[s.partIndex], n = s.position.length / 3;
      out.position.set(s.position, v0 * 3);
      out.normal.set(s.normal, v0 * 3);
      out.uv.set(faceUv(p, model.face), v0 * 2);
      out.color.set(p.col, v0 * 4);
      for (let k = 0; k < n * 4; k++) {
        const b = skin.bones[s.skinIndex[k]], at = v0 * 4 + k;
        out.skinIndex[at] = b.bone >= 0 ? b.bone : boneCount;
        out.skinWeight[at] = s.skinWeight[k];
        if (b.offset) { out.seamX[at] = b.offset[0]; out.seamY[at] = b.offset[1]; out.seamZ[at] = b.offset[2]; }
      }
      for (let k = 0; k < p.idx.length; k++) out.index[i0 + k] = p.idx[k] + v0;
      v0 += n; i0 += p.idx.length;
    }
    return out;
  }

  // What the creatures of one packs share: looks by key ({ users, promise }), textures by name and
  // materials by run key ({ users, ... }), and the identity bind matrix.
  const CREATURES = new WeakMap();
  function creatureShared(T, packs) {
    let s = CREATURES.get(packs);
    if (!s) CREATURES.set(packs, s = { looks: new Map(), textures: new Map(), materials: new Map(), identity: new T.Matrix4() });
    return s;
  }

  // A run's material, shared by its key (characterMaterial, skinned, its dye as its color), and the
  // textures it takes; released with releaseMaterial.
  function runMaterial(T, shared, model, run) {
    let e = shared.materials.get(run.key);
    if (!e) {
      const names = [];
      const textureOf = (name) => {
        const img = model.textures[name];
        if (!img) return null;
        let t = shared.textures.get(name);
        if (!t) shared.textures.set(name, t = { texture: characterTexture(T, img, model.texinfo[name]), users: 0 });
        t.users++;
        names.push(name);
        return t.texture;
      };
      const mat = characterMaterial(T, run.part, run.rs, run.part.texture ? textureOf(run.part.texture) : null, textureOf, true);
      mat.color.setRGB(...hexRgb(run.dye));
      shared.materials.set(run.key, e = { material: mat, users: 0, names });
    }
    e.users++;
    return e.material;
  }
  function releaseMaterial(shared, key) {
    const e = shared.materials.get(key);
    if (!e || --e.users > 0) return;
    shared.materials.delete(key);
    e.material.dispose();
    for (const name of e.names) {
      const t = shared.textures.get(name);
      if (t && --t.users <= 0) { shared.textures.delete(name); t.texture.dispose(); }
    }
  }

  // A look on the GPU: creatureLook, a geometry and a material per run, the skeleton's inverse bind
  // worlds; null when creatureLook has none.
  async function gpuLook(T, packs, spec, shared) {
    const look = await creatureLook(packs, spec);
    if (!look) return null;
    const bones = look.model.bones, inverse = new Float64Array(bones.length * 16);
    bones.forEach((b, i) => inverse.set(invert4(b.world), i * 16));
    const draws = look.runs.map((run) => {
      const a = mergeRun(look, run), g = new T.BufferGeometry();
      g.setAttribute('position', new T.BufferAttribute(a.position, 3));
      g.setAttribute('normal', new T.BufferAttribute(a.normal, 3));
      g.setAttribute('uv', new T.BufferAttribute(a.uv, 2));
      g.setAttribute('color', new T.BufferAttribute(a.color, 4, true));
      g.setAttribute('skinIndex', new T.BufferAttribute(a.skinIndex, 4));
      g.setAttribute('skinWeight', new T.BufferAttribute(a.skinWeight, 4));
      g.setAttribute('mwSeamX', new T.BufferAttribute(a.seamX, 4));
      g.setAttribute('mwSeamY', new T.BufferAttribute(a.seamY, 4));
      g.setAttribute('mwSeamZ', new T.BufferAttribute(a.seamZ, 4));
      g.setIndex(new T.BufferAttribute(a.index, 1));
      // Culled by the sphere that holds the idle (the bind pose's own bounds don't follow it).
      g.computeBoundingSphere();
      g.boundingSphere.center.set(look.sphere[0], look.sphere[1], look.sphere[2]);
      g.boundingSphere.radius = look.sphere[3];
      return { geometry: g, material: runMaterial(T, shared, look.model, run), key: run.key };
    });
    return { bones, inverse, clip: look.clip, draws, scale: look.scale, height: look.height, radius: look.radius };
  }

  async function makeCreature(T, packs, spec) {
    const shared = creatureShared(T, packs), key = lookKey(spec);
    let entry = shared.looks.get(key);
    if (!entry) {
      shared.looks.set(key, entry = { users: 0, promise: null });
      entry.promise = gpuLook(T, packs, spec, shared);
    }
    entry.users++;
    // The look's last creature gone: its geometries and its share of the materials go too.
    const release = () => {
      if (--entry.users > 0) return;
      if (shared.looks.get(key) === entry) shared.looks.delete(key);
      entry.promise.then((look) => {
        if (!look) return;
        for (const d of look.draws) { d.geometry.dispose(); releaseMaterial(shared, d.key); }
      }, () => {});
    };
    let look;
    try { look = await entry.promise; } catch (e) { release(); throw e; }
    if (!look) { release(); return null; }

    // The bone texture (three.js's layout: 4 texels a bone, rows a multiple of 4 wide): the skeleton's
    // bones, then the identity. Without an idle, the bind pose (every skin matrix the identity).
    const n = look.bones.length + 1, size = Math.max(4, Math.ceil(Math.sqrt(n * 4) / 4) * 4);
    const data = new Float32Array(size * size * 4);
    for (let b = 0; b < n; b++) data[b * 16] = data[b * 16 + 5] = data[b * 16 + 10] = data[b * 16 + 15] = 1;
    const boneTexture = new T.DataTexture(data, size, size, 1023 /* RGBAFormat */, 1015 /* FloatType */);
    boneTexture.needsUpdate = true;
    const animator = look.clip ? new ClipAnimator(look.bones) : null;
    if (animator) {
      animator.play(look.clip, true);
      animator.process(+spec.phase || 0);
    }
    const world = new Float64Array(look.bones.length * 16);
    let dirty = !!animator, carry = 0, disposed = false;
    // three.js poses a skinned mesh's skeleton once a frame before drawing it (WebGLObjects.update)
    // and binds its boneTexture: the meshes below are plain meshes flagged isSkinnedMesh, all on this.
    const skeleton = {
      boneTexture,
      update() {
        if (!dirty || disposed) return;
        dirty = false;
        animator.evaluate();
        writeBoneMatrices(look.bones, animator.locals, look.inverse, world, data);
        boneTexture.needsUpdate = true;
      },
    };
    const object = new T.Group(), body = new T.Group();
    object.name = 'creature ' + spec.race;
    body.scale.setScalar(look.scale);
    body.updateMatrix();
    body.matrixAutoUpdate = false;
    object.add(body);
    for (const d of look.draws) {
      const mesh = new T.Mesh(d.geometry, d.material);
      mesh.isSkinnedMesh = true;
      mesh.skeleton = skeleton;
      mesh.bindMatrix = mesh.bindMatrixInverse = shared.identity;
      mesh.matrixAutoUpdate = false;
      body.add(mesh);
    }
    return {
      object, height: look.height, radius: look.radius,
      update(ms) {
        if (!animator || disposed || !(ms > 0)) return;
        const total = carry + ms, whole = Math.floor(total);
        carry = total - whole;
        if (whole > 0) { animator.process(whole); dirty = true; }
      },
      dispose() {
        if (disposed) return;
        disposed = true;
        object.removeFromParent();
        boneTexture.dispose();
        release();
      },
    };
  }

  root.MabiWikiViewer = {
    open,
    openRace,
    openProp,
    usePackFiles,
    usePacks,
    // For the export page: whether the game's files are open ('ready', 'allow', 'choose'), the kept
    // game folder's handle, using a folder as the game folder, and writing the models.
    // packs(): this session's open packs (after state() says 'ready'); allow() and choose(): from a
    // click, the kept folder again or a new one (region3d.js uses these, the same folder as here).
    // Without showDirectoryPicker (canChoose() false) the page picks the package folder with
    // <input webkitdirectory> and gives its files to useFiles().
    access: { state: accessState, kept: () => idbGet('folder').catch(() => null), useFolder, packs: () => packsPromise, allow: allowKept, choose: chooseFolder,
      canChoose: () => !!root.showDirectoryPicker, useFiles: usePackFiles, writableGameFolder, writeIntoFolder },
    exportModels,
    frameRate, // the frame rate the 3D views draw at (region3d.js uses it too)
    zip: (prefix) => P().zipWriter(prefix), // exportModels' dir where the browser can't write to a folder
    ready: packsLib, // packs.js loaded
    core: { get Packs() { return P().Packs; }, get HostedPacks() { return packClasses().HostedPacks; }, mtLowBytes, parsePmg, parseFrm, decodeDds, convertItem, findRow, slotOf, summarizeRenderState,
      convertRace, raceRow, parseRaceScript, parseSkeleton, parseAni, poseMatrices, posePart, poseModel, loadPose, racePoses, motionIndex, findMotion,
      convertMesh, byBase, materials, texture, applyRS, ensureThree, asText, propClasses, setSkeletons, setStatics, propModel, convertProp, propMaterial, partColor,
      renderState, litStages, readsModifier, litMaterial, litUniforms, setWalkerLight,
      // Creatures (region3d.js's walker), and their pure half for the Node test.
      makeCreature, creatureLook, mergeRun, lookColor, lookKey, lookOptions, characterMaterial, characterTexture,
      bodyShape, bodyPartScale, scaleBodyPart, parseFaceEmotions, emotionFrame, faceOffset, faceLook, faceUv, partDye,
      weldSets, bindSkin, boneMatrices, skinMatrices, skinPositions, parseAnimation, ClipAnimator, writeBoneMatrices,
      sampleKey, slerpInto, quaternionMatrix, classifierMatches, gameMotionClass, idlePath,
      // Prop animations (propModel's bones, animation and each mesh's boneIndex).
      posedBoneWorlds, boneDeltas, staticAnimation, animationMs, setAnimation, setResources, propStates, propStateFile },
  };
})(typeof window !== 'undefined' ? window : globalThis);
