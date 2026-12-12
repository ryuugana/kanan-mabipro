/* Mabinogi Wiki: walk a region in 3D (full screen, free flight).
 *
 *   MabiWikiRegion.open(regionFolder, options) -> { close() }
 *
 * regionFolder is the region's folder under data/world (uladh_main for Tir Chonaill). The ground
 * and the props come straight from the player's own packs, read in the browser with viewer3d.js's
 * pack reader and model converter (the same game folder the 3D models use); nothing is converted
 * ahead of time. options: x, y (where to start, in game units), title, creatures (false: no NPCs or
 * monsters), who(kind 'npc' | 'mob' | 'boss', id) -> { name, href } (a creature's name and page, from the
 * page's data).
 *
 * The formats were read in the client's own code (the debug DLLs of the client build that runs a
 * server's NPCs): see the readers below.
 *
 * MabiWikiRegion.core: the readers and the ground builder without any page (used by the Node test).
 */
(function (root) {
  'use strict';

  const V = () => root.MabiWikiViewer;

  // ======================================================================================
  // .area files (data/world/<region>/<area>.area)
  // ======================================================================================
  // Read as the client reads them (_Terrain/Mabinogi_AreaContext_Load.cpp, CArea::LoadAreaPlaneInfo,
  // CPlaneLoader::Load and LoadDesc). Little-endian; strings are UTF-16 ending in a 0 character.
  //
  //   header   u16 version (0xCA), u16, u32 file size, u32 area id (region << 16 | area), server
  //            name, area name, u32 planes along x, u32 planes along y, u32, u32, u32 event count,
  //            u32 prop count, f32 lowest and f32 highest ground, u32 x 3, then the area's four
  //            corners (x, height, y) x 4: (0,0) (0,1) (1,1) (1,0).
  //   props    u32 version (0xCA), u32 count; each: u32 class id (db/propdb.xml ClassID), the
  //            entity part, u8 x 2, f32 scale, f32 direction (radians), f32 x 6 its bounding box
  //            (min x, height, y, max x, height, y), u32, u32 x 9 colors, title, state, parameters.
  //   events   (count in the header) each: the entity part, u32 type, parameters.
  //   planes   x-major (for each x, each y): see readPlane.
  //
  //   entity part:  u64 id, name, f32 x, y, height, u8 shape count, u32, then shapes of
  //                 f32 x 6 (direction x 4, half lengths x 2), u32, f32 x 6 (centre, box).
  //   parameters:   u8 count; each u8, u32 event type, u32 signal type, name, XML.
  //
  // Coordinates: x and y are the ground (the minimap's axes, y up the map); height is up. The
  // game's 3D space is (x, height, y), left-handed.

  const PLANE = 800;  // IArea::PlaneWidth
  const CELL = 200;   // a plane is 4 x 4 cells, so 5 x 5 height points

  class Reader {
    constructor(d) { this.d = d; this.v = new DataView(d.buffer, d.byteOffset, d.byteLength); this.p = 0; }
    u8() { return this.d[this.p++]; }
    u16() { const x = this.v.getUint16(this.p, true); this.p += 2; return x; }
    u32() { const x = this.v.getUint32(this.p, true); this.p += 4; return x; }
    // 64-bit ids as hex strings (a JavaScript number loses their low bits).
    u64() { const lo = this.v.getUint32(this.p, true), hi = this.v.getUint32(this.p + 4, true); this.p += 8; return hi.toString(16).padStart(8, '0') + lo.toString(16).padStart(8, '0'); }
    f32() { const x = this.v.getFloat32(this.p, true); this.p += 4; return x; }
    fs(n) { const a = []; for (let i = 0; i < n; i++) a.push(this.f32()); return a; }
    str() {
      let e = this.p;
      while (e + 1 < this.d.length && (this.d[e] || this.d[e + 1])) e += 2;
      const s = new TextDecoder('utf-16le').decode(this.d.subarray(this.p, e));
      this.p = e + 2;
      return s;
    }
  }

  function readEntity(r) {
    const e = { id: r.u64(), name: r.str(), pos: r.fs(3), shapes: [] };
    const n = r.u8(); r.u32();
    for (let i = 0; i < n; i++) { const a = r.fs(6); r.u32(); e.shapes.push(a.concat(r.fs(6))); }
    return e;
  }
  function readParams(r) {
    const out = [];
    for (let n = r.u8(); n > 0; n--) out.push({ flag: r.u8(), event: r.u32(), signal: r.u32(), name: r.str(), xml: r.str() });
    return out;
  }

  // A plane (CPlaneLoader::Load, LoadDesc):
  //   u8, u8, u8 x 4 its textures (tile ids, db/tileindex.data), u8 has a terrain block (then its
  //   u64 prop id: the ground there is that prop's mesh), u8 custom tiling, 16 bytes (custom: each
  //   cell's texture, 0 or 1, cell (i, j) at i * 4 + j), f32 lowest and highest point, 25 points of
  //   16 bytes (f32 height, f32 normal x, f32 normal z, u32 color; point (i, j) at i * 5 + j, i
  //   along x), then 8 x 8 pairs of bytes: a and b at [r][c] (r along x). Auto tiling: a marks
  //   each corner of each cell (r = 2i..2i+1, c = 2j..2j+1) as the second ground or the first.
  //   Custom: a picks the tile in the texture, b its rotation.
  //
  // The wide form (newer areas: the Drama Iria season 2 scenes) starts with a u32 (a running plane
  // number) and stores the four textures as u32s: 576 bytes, 16 more (planeFormat tells them apart).
  function readPlane(r, wide) {
    const p = { tex: [0, 0, 0, 0] };
    if (wide) r.u32();
    r.u8(); r.u8();
    for (let i = 0; i < 4; i++) p.tex[i] = wide ? r.u32() : r.u8();
    p.block = r.u8() ? r.u64() : '';
    p.custom = !!r.u8();
    p.cellTex = r.d.slice(r.p, r.p + 16); r.p += 16;
    p.lo = r.f32(); p.hi = r.f32();
    p.h = new Float32Array(25); p.nx = new Float32Array(25); p.nz = new Float32Array(25); p.col = new Uint32Array(25);
    for (let i = 0; i < 25; i++) { p.h[i] = r.f32(); p.nx[i] = r.f32(); p.nz[i] = r.f32(); p.col[i] = r.u32(); }
    p.a = new Uint8Array(64); p.b = new Uint8Array(64);
    for (let i = 0; i < 64; i++) { p.a[i] = r.u8(); p.b[i] = r.u8(); }
    return p;
  }

  // Which plane form the file uses (the header doesn't say): the narrow one (560 bytes, +8 with a
  // terrain block) or the wide one (576, +8); true for wide. The planes must fit in the file (a few
  // bytes, up to some hundred, follow the last one), and the right form reads as planes: flags of 0
  // or 1, the lowest point under the highest, heights between them (the first 16 planes counted; the
  // narrow form wins a tie, and a few planes of some areas break the height rule).
  function planeFormat(d, at, count) {
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const odd = (wide) => {
      const size = wide ? 576 : 560, head = wide ? 22 : 6;
      let o = at, bad = 0;
      for (let i = 0; i < count; i++) {
        if (o + size > d.length) return Infinity;
        const blk = d[o + head];
        if (i < 16) {
          const c = o + head + 1 + (blk ? 8 : 0), lo = dv.getFloat32(c + 17, true), hi = dv.getFloat32(c + 21, true);
          if (blk > 1 || d[c] > 1 || !(lo <= hi)) bad += 25;
          else for (let k = 0; k < 25; k++) { const h = dv.getFloat32(c + 25 + k * 16, true); if (!(h >= lo - 1 && h <= hi + 1)) bad++; }
        }
        o += size + (blk ? 8 : 0);
      }
      return bad;
    };
    const narrow = odd(false), wide = odd(true);
    if (narrow === Infinity && wide === Infinity) throw new Error('unknown plane layout');
    return wide < narrow;
  }

  function readArea(d) {
    const r = new Reader(d);
    const h = { version: r.u16() };
    r.u16(); r.u32();
    h.id = r.u32(); h.server = r.str(); h.name = r.str();
    h.px = r.u32(); h.py = r.u32();
    r.u32(); r.u32();
    h.events = r.u32(); h.props = r.u32();
    h.lo = r.f32(); h.hi = r.f32();
    r.u32(); r.u32(); r.u32();
    h.corners = [r.fs(3), r.fs(3), r.fs(3), r.fs(3)];
    h.x0 = Math.min(...h.corners.map((c) => c[0])); h.y0 = Math.min(...h.corners.map((c) => c[2]));
    // The props' version: 0xCA, or 0xCB in the newer areas (same layout).
    const pv = h.version === 0xca ? r.u32() : 0;
    if (pv !== 0xca && pv !== 0xcb) throw new Error('not an area file');
    const count = r.u32();
    const props = [];
    for (let i = 0; i < count; i++) {
      const cls = r.u32(), e = readEntity(r);
      e.cls = cls; r.u8(); r.u8();
      e.scale = r.f32(); e.dir = r.f32(); e.box = r.fs(6); r.u32();
      e.colors = []; for (let k = 0; k < 9; k++) e.colors.push(r.u32());
      e.title = r.str(); e.state = r.str(); e.params = readParams(r);
      props.push(e);
    }
    const events = [];
    for (let i = 0; i < h.events; i++) { const e = readEntity(r); e.type = r.u32(); e.params = readParams(r); events.push(e); }
    const wide = planeFormat(d, r.p, h.px * h.py);
    const planes = [];
    for (let x = 0; x < h.px; x++) { const col = []; for (let y = 0; y < h.py; y++) col.push(readPlane(r, wide)); planes.push(col); }
    return { ...h, propList: props, eventList: events, planes };
  }

  // ======================================================================================
  // Ground textures (CPlaneTexDesc, CPlane::FillRenderMeshImmediate)
  // ======================================================================================
  // A plane's four textures are [first ground, first-to-second transition, second-to-? atlas,
  // second ground]; each transition texture is a 4 x 4 atlas of 128-pixel tiles: column 0 the first
  // ground, columns 1-3 edges, inside and outside corners; the four rows are variants.
  //
  // Auto tiling: when all 16 cells are alike, the plane shows one texture (the first ground, or
  // the second when every corner is marked) stretched over it, cell (i, j) taking atlas tile
  // (column i, row 3 - j). Otherwise each cell's corners make a 4-bit pattern (marked [2i+1][2j]
  // 8, [2i][2j] 4, [2i+1][2j+1] 2, [2i][2j+1] 1); 15 draws the third texture's column 0, the rest
  // the second texture: PATTERN gives the column and turn, the row is random (the game rolls it;
  // here a fixed seed per plane, so the ground doesn't change between visits). 6 and 9 (diagonal)
  // draw like 0 and 15 (the column-0 tile, a random turn).
  //
  // Custom tiling: each cell picks its texture (cellTex: 0 the first, 1 the fourth), its tile
  // (a: column [2i+1][2j] * 2 + [2i][2j], row [2i+1][2j+1] * 2 + [2i][2j+1]) and its turn (b: the
  // first marked of [2i][2j] 0, [2i+1][2j] 90, [2i+1][2j+1] 180, [2i][2j+1] 270 degrees).

  const PATTERN = [[1, -1], [2, 180], [2, 270], [3, 180], [2, 90], [3, 90], [1, -1], [4, 180],
    [2, 0], [1, -1], [3, 270], [4, 270], [3, 0], [4, 90], [4, 0], [1, -1]];
  const EPS = 1 / 1024;

  // A tile's four UV corners (corner k = [u, v]), turned: 90 takes each corner from the one before,
  // 180 from two on, 270 from the next.
  function tileUV(col, row, turn) {
    const uL = col * 0.25 + EPS, uR = (col + 1) * 0.25 - EPS, vA = row * 0.25 + EPS, vB = (row + 1) * 0.25 - EPS;
    const c = [[uL, vA], [uR, vA], [uR, vB], [uL, vB]];
    const s = turn === 90 ? 3 : turn === 180 ? 2 : turn === 270 ? 1 : 0;
    return [0, 1, 2, 3].map((k) => c[(k + s) % 4]);
  }

  // A small deterministic random number source (xorshift32), seeded per plane.
  function rng(seed) {
    let s = (seed >>> 0) || 0x9e3779b9;
    return (n) => { s ^= s << 13; s >>>= 0; s ^= s >>> 17; s ^= s << 5; s >>>= 0; return s % n; };
  }

  // A growing mesh in the compact form the ground is drawn from: pos f32 x 3 (game x, height, y),
  // nrm i8 x 4 (unit normal x 127, 0), uv u16 x 2 (x 65535), col u8 x 4 (the point's color, 0x80
  // neutral; alpha), idx u32. done() trims the arrays to what was used.
  class MeshBuf {
    constructor() { this.n = 0; this.t = 0; this.grow(256, 384); }
    grow(nv, ni) {
      const cp = (A, old, k) => { const a = new A(k); if (old) a.set(old.subarray(0, Math.min(old.length, k))); return a; };
      this.pos = cp(Float32Array, this.pos, nv * 3); this.nrm = cp(Int8Array, this.nrm, nv * 4);
      this.uv = cp(Uint16Array, this.uv, nv * 2); this.col = cp(Uint8Array, this.col, nv * 4);
      this.idx = cp(Uint32Array, this.idx, ni); this.cv = nv; this.ci = ni;
    }
    room(nv, ni) { if (this.n + nv > this.cv || this.t + ni > this.ci) this.grow(Math.max(this.cv * 2, this.n + nv), Math.max(this.ci * 2, this.t + ni)); }
    // A plane point (pt = i * 5 + j) at (x, y) with the given UV: its index.
    vert(p, pt, x, y, u, v) {
      const k = this.n++, c = p.col[pt], nx = p.nx[pt], nz = p.nz[pt], l = 127 / Math.sqrt(nx * nx + 1 + nz * nz);
      this.pos[k * 3] = x; this.pos[k * 3 + 1] = p.h[pt]; this.pos[k * 3 + 2] = y;
      this.nrm[k * 4] = Math.round(nx * l); this.nrm[k * 4 + 1] = Math.round(l); this.nrm[k * 4 + 2] = Math.round(nz * l);
      this.uv[k * 2] = Math.round(Math.min(1, Math.max(0, u)) * 65535); this.uv[k * 2 + 1] = Math.round(Math.min(1, Math.max(0, v)) * 65535);
      // The point's color (0x80 is neutral); an alpha byte of 1 means opaque.
      const a = c >>> 24;
      this.col[k * 4] = (c >>> 16) & 255; this.col[k * 4 + 1] = (c >>> 8) & 255; this.col[k * 4 + 2] = c & 255; this.col[k * 4 + 3] = a === 1 ? 255 : a;
      return k;
    }
    tri(a, b, c) { this.idx[this.t++] = a; this.idx[this.t++] = b; this.idx[this.t++] = c; }
    done() {
      return { pos: this.pos.slice(0, this.n * 3), nrm: this.nrm.slice(0, this.n * 4), uv: this.uv.slice(0, this.n * 2),
        col: this.col.slice(0, this.n * 4), idx: this.idx.slice(0, this.t), verts: this.n };
    }
  }

  // The ground of one area as meshes per texture: { tile id: { pos, nrm, uv, col, idx, verts } }
  // (MeshBuf's form, game coordinates). Planes standing on a terrain block are left out (the
  // block's mesh is the ground there), and so are tiles skip(tile id) says no to.
  //
  // A plane showing one stretched texture shares its 25 points between its cells (the UVs meet:
  // point (i, j) is at (i / 4, 1 - j / 4) of the texture), and when it is also flat, level and of
  // one color it is a single quad: the same picture with far fewer points (most of a big field).
  function buildGround(area, skip) {
    const bufs = new Map();
    const get = (t) => {
      let m = bufs.get(t);
      if (!m) bufs.set(t, (m = new MeshBuf()));
      return m;
    };
    const at = new Int32Array(25);
    for (let x = 0; x < area.px; x++) {
      for (let y = 0; y < area.py; y++) {
        const p = area.planes[x][y];
        if (p.block) continue;
        const ox = area.x0 + x * PLANE, oy = area.y0 + y * PLANE;
        // Auto: all cells alike (CountTileSet_Auto: 16 cells with no corner marked, or 16 with all four).
        // p.a holds the plane's 8 x 8 corner marks, row by row ([r][c] at r * 8 + c): cell (i, j) owns
        // the 2 x 2 block at rows 2i and 2i + 1, columns 2j and 2j + 1, so with e = [2i][2j] its marks
        // are e ([2i][2j]), e + 1 ([2i][2j+1]), e + 8 ([2i+1][2j]) and e + 9 ([2i+1][2j+1]). The same
        // e is used below for the tiling (the [..][..] names in the comment above the PATTERN table).
        let all = 0, none = 0;
        for (let i = 0; i < 4; i++) for (let j = 0; j < 4; j++) {
          const e = 2 * i * 8 + 2 * j, n = p.a[e] + p.a[e + 1] + p.a[e + 8] + p.a[e + 9];
          if (n === 4) all++; else if (n === 0) none++;
        }
        if (!p.custom && (all === 16 || none === 16)) {
          const tex = all === 16 ? p.tex[3] : p.tex[0];
          if (!tex || (skip && skip(tex))) continue;
          const m = get(tex);
          let flat = true;
          for (let k = 1; k < 25 && flat; k++) flat = p.h[k] === p.h[0] && p.nx[k] === p.nx[0] && p.nz[k] === p.nz[0] && p.col[k] === p.col[0];
          if (flat && p.nx[0] === 0 && p.nz[0] === 0) {
            m.room(4, 6);
            const a = m.vert(p, 0, ox, oy, 0, 1), b = m.vert(p, 20, ox + PLANE, oy, 1, 1), c = m.vert(p, 24, ox + PLANE, oy + PLANE, 1, 0), d = m.vert(p, 4, ox, oy + PLANE, 0, 0);
            m.tri(a, d, b); m.tri(d, c, b);
            continue;
          }
          m.room(25, 96);
          for (let i = 0; i <= 4; i++) for (let j = 0; j <= 4; j++) at[i * 5 + j] = m.vert(p, i * 5 + j, ox + i * CELL, oy + j * CELL, i / 4, 1 - j / 4);
          for (let i = 0; i < 4; i++) for (let j = 0; j < 4; j++) {
            const q0 = at[i * 5 + j], q1 = at[(i + 1) * 5 + j], q2 = at[(i + 1) * 5 + j + 1], q3 = at[i * 5 + j + 1];
            m.tri(q0, q3, q1); m.tri(q3, q2, q1);
          }
          continue;
        }
        const roll = rng((area.id * 131 + x) * 977 + y);
        for (let i = 0; i < 4; i++) {
          for (let j = 0; j < 4; j++) {
            const e = 2 * i * 8 + 2 * j;
            let tex, uv;
            if (p.custom) {
              tex = p.cellTex[i * 4 + j] ? p.tex[3] : p.tex[0];
              const col = p.a[e + 8] * 2 + p.a[e], row = p.a[e + 9] * 2 + p.a[e + 1];
              const turn = p.b[e] ? 0 : p.b[e + 8] ? 90 : p.b[e + 9] ? 180 : p.b[e + 1] ? 270 : 0;
              uv = tileUV(col, 3 - row, turn);
            } else {
              const pat = p.a[e + 8] * 8 + p.a[e] * 4 + p.a[e + 9] * 2 + p.a[e + 1];
              const [kind, turn] = PATTERN[pat];
              tex = pat === 15 ? p.tex[2] : p.tex[1];
              const row = roll(4), t = turn < 0 ? roll(4) * 90 : turn;
              uv = tileUV(kind - 1, 3 - row, t);
            }
            if (!tex || (skip && skip(tex))) continue;
            const m = get(tex);
            m.room(4, 6);
            // Corners as the game builds them: (i, j), (i+1, j), (i+1, j+1), (i, j+1), with UV
            // corners 3, 2, 1, 0; triangles (0, 3, 1) and (3, 2, 1).
            const q0 = m.vert(p, i * 5 + j, ox + i * CELL, oy + j * CELL, uv[3][0], uv[3][1]);
            const q1 = m.vert(p, (i + 1) * 5 + j, ox + (i + 1) * CELL, oy + j * CELL, uv[2][0], uv[2][1]);
            const q2 = m.vert(p, (i + 1) * 5 + j + 1, ox + (i + 1) * CELL, oy + (j + 1) * CELL, uv[1][0], uv[1][1]);
            const q3 = m.vert(p, i * 5 + j + 1, ox + i * CELL, oy + (j + 1) * CELL, uv[0][0], uv[0][1]);
            m.tri(q0, q3, q1); m.tri(q3, q2, q1);
          }
        }
      }
    }
    const out = new Map();
    for (const [t, m] of bufs) out.set(t, m.done());
    return out;
  }

  // db/tileindex.data (a DDBINFILE2 table): tile id -> texture name (material/terrain/<name>/<name>.dds).
  function readTileIndex(d) {
    const out = new Map();
    if (!d || new TextDecoder('latin1').decode(d.subarray(0, 10)) !== 'DDBINFILE2') return out;
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const schemaLen = dv.getUint32(16, true), poolSize = dv.getUint32(20, true), recSize = dv.getUint32(24, true);
    const schema = new TextDecoder('latin1').decode(d.subarray(40, 16 + schemaLen)).replace(/\0/g, '');
    const parts = schema.split('|');
    const [sname, ssize] = parts[0].split('%');
    const field = (name) => { const m = new RegExp(sname + '\\.' + name + '%(\\d+)').exec(schema); return m ? +m[1] : -1; };
    const fid = field('TileID'), fname = field('TileName'), size = +ssize;
    const pool = 16 + schemaLen, recs = pool + poolSize;
    if (fid < 0 || fname < 0 || !size) return out;
    for (let at = recs; at + size <= recs + recSize; at += size) {
      const id = dv.getInt32(at + fid, true), so = dv.getUint32(at + fname, true);
      let e = pool + so; while (e < d.length && d[e]) e++;
      out.set(id, new TextDecoder('latin1').decode(d.subarray(pool + so, e)).toLowerCase());
    }
    return out;
  }

  // A region id's folder: the .rgn whose header names it (u32 version, u32 size, u32 region id at
  // byte 8), else null. A folder name is passed through (an id may come as a number or as digits).
  // A few ids are in two folders (106: arenatest001 and iria_sw_beginner_dg_before; 60208:
  // tin_bamboofr_oriental and village_a): the one not named a test, then the one with more area
  // data, is the region.
  async function regionFolder(packs, region) {
    if (typeof region === 'string' && /^\d+$/.test(region.trim())) region = +region;
    if (typeof region !== 'number') return String(region);
    const map = await packs.once('rgnids', async () => {
      const out = new Map(), weight = (f) => {
        let n = /test/i.test(f) ? -1e12 : 0;
        for (const [k, e] of packs.entries) if (k.startsWith('world/' + f + '/') && k.endsWith('.area') && !k.slice(7 + f.length).includes('/')) n += e.size || 0;
        return n;
      };
      for (const n of packs.entries.keys()) {
        const m = /^world\/([^/]+)\/\1\.rgn$/.exec(n);
        if (!m) continue;
        const d = await packs.read(n);
        if (!d || d.length < 12) continue;
        const id = new DataView(d.buffer, d.byteOffset, d.byteLength).getUint32(8, true), old = out.get(id);
        if (!old || weight(m[1]) > weight(old)) out.set(id, m[1]);
      }
      return out;
    });
    return map.get(region) || null;
  }

  // The region's areas: data/world/<region>/*.area (the variant folders under it are other setups).
  function areaFiles(packs, region) {
    const dir = 'world/' + region.toLowerCase() + '/';
    return [...packs.entries.keys()].filter((n) => n.startsWith(dir) && n.endsWith('.area') && !n.slice(dir.length).includes('/')).sort();
  }

  // db/propdb.xml's classes, a prop's skeletons (its .set) and its model in a state: viewer3d.js's
  // (the prop pages' viewer reads them the same way).
  const propClasses = (packs) => V().core.propClasses(packs);
  const setSkeletons = (d) => V().core.setSkeletons(d);
  const propModel = (packs, cls, out, state) => V().core.propModel(packs, cls, out, state);

  // A region folder's id: the u32 at byte 8 of its .rgn, else null.
  async function regionIdOf(packs, folder) {
    const f = String(folder).toLowerCase(), d = await packs.read('world/' + f + '/' + f + '.rgn');
    return d && d.length >= 12 ? new DataView(d.buffer, d.byteOffset, d.byteLength).getUint32(8, true) : null;
  }

  // ======================================================================================
  // The main light (what the ground and the terrain blocks are lit by: viewer3d.js litMaterial)
  // ======================================================================================
  // As the client sets it for a region (Pleione CRegion::SetRegionSetting, retail _unnamed_013.cpp
  // FUN_63CE831B):
  //   indoor (the .rgn's scene type 100): the region file's own main light color, ambient color and
  //     light direction (FUN_63CE8087 / FUN_63CE81D0, the indoor and dungeon settings);
  //   outdoor: the atmosphere (Renderer2 CAtmosphere::Update): MainLight and MainLightAmbient (the
  //     timetables' slots 0 and 1) at the sky time and weather, and a light that turns with the sky
  //     time t: normalize(-sin a, -1.3333558, -cos a), a = t x 3.14159 x 2. Regions 1000 and 218 are
  //     fixed at sky time 0.75 and weather 0.5, region 500 at 0.5 and 0.2, then the light is set to
  //     (0.4, -1, 0.4); a region file's useskytime holds the sky time at skytime / 24 (CWorld::Render).
  // In the game the sky time and the weather follow the server's clock: the walker shows clear
  // weather (0) at the hour the reader picks (the settings' Time of day, noon at first).
  // The D3DLIGHT9 the client makes of them (CRenderStateMgr::EnableMainLight, Renderer2 FUN_10009a03;
  // its constants 255, 0.25 and 0.5 read from the DLL): ambient = MainLightAmbient / 255 x 0.25,
  // diffuse = MainLight / 255 x 0.5 / (-the direction's height) x the light level (1).
  // The same tables give the rest of what the time of day changes (CTimeColorTable: a color is slot
  // = its offset / 0x14 into the picked colors): Global (slot 3), multiplying every part whose
  // material has EnableGlbClrOvr (viewer3d.js setWalkerLight, which also turns the gloss maps read
  // at Gloss coordinates to the light), and Sky (slot 12), multiplying the sky
  // dome's gradation (skyDome).
  // { indoor, own: the region's own sky time (fixed or useskytime) or null when the hour applies,
  //   sky: the sky gradation's file (null indoors), at(t): the light at sky time t (0..1, noon 0.5;
  //   the region's own when it has one) }, or null when the region file can't be read (the walker
  //   then keeps its own lights).
  // at(t): { ambient, diffuse: [r, g, b], toward: toward the light in the drawn space (y mirrored),
  //   global, sky: [r, g, b] 0..1, t: the sky time used, why }.
  async function regionAtmosphere(packs, folder) {
    const f = String(folder).toLowerCase(), dir = 'world/' + f + '/';
    const rgn = readRegionLight(await packs.read(dir + f + '.rgn'));
    if (!rgn) return null;
    if (rgn.indoor) {
      // Indoors: the region file's light (the Global stays white here: not read yet).
      const l = Object.assign(d3dLight(rgb(rgn.light), rgb(rgn.ambient), rgn.dir, 'indoor (the region file)'), { global: [1, 1, 1], sky: [1, 1, 1], t: null });
      return { indoor: true, own: 0, sky: null, at: () => l };
    }
    // The timetables: the ones the client loads at start (CPleione::BeginBackgroundLoading: clear,
    // cloudy, ...), unless the region's own variation lists others (its environment/timetables
    // replace the list: PleioneD FUN_639d70b2). The region's variation is the one its .rgn names
    // (the string a version 103 file has after the area names, IRegion +0x120, which
    // CGameRegion::SetActiveRegion applies; Avon's, Physis's); the region folder's other variation
    // files (Shadow Missions, events: Dunbarton's region_e_variation_1.xml is its Shadow Realm) are
    // the server's to switch on, and aren't.
    const pick = rgn.variation ? (rgn.variation.includes('/') ? rgn.variation.replace(/\\/g, '/').replace(/^data\//i, '') : dir + rgn.variation).toLowerCase() : null;
    const variation = pick ? ((await packs.text(pick)) || '').replace(/<!--[\s\S]*?-->/g, '') : '';
    const listed = [...variation.matchAll(/<timetable>\s*([^<]*?)\s*<\/timetable>/gi)].map((m) => m[1]);
    const names = listed.length ? listed.slice(0, 2) : ['timetable_clear.raw', 'timetable_cloudy.raw'];
    const tables = await Promise.all(names.map((n) => packs.read('gfx/fx/atmosphere/' + n.toLowerCase())));
    const fixed = { 1000: [0.75, 0.5], 218: [0.75, 0.5], 500: [0.5, 0.2] }[rgn.id];
    const own = fixed ? fixed[0] : rgn.skyHours != null ? rgn.skyHours / 24 : null;
    const w = fixed ? fixed[1] : 0;
    // The sky gradation (CGameRegion, Pleione): sky_tirnanog in region 35, sky_falias in 500, else
    // sky_default (db/renderer_resource.xml names their files in material/fx/skydome/); a variation's
    // environment/skygradation replaces it (CRegionVariationContext::Apply: a file there).
    const skyName = rgn.id === 35 ? 'sky_tirnanog' : rgn.id === 500 ? 'sky_falias' : 'sky_default';
    const vsky = /<skygradation>\s*([^<]*?)\s*<\/skygradation>/i.exec(variation);
    let sky = vsky ? 'material/fx/skydome/' + vsky[1].toLowerCase() : null;
    if (!sky) {
      const res = (await packs.text('db/renderer_resource.xml')) || '';
      const m = new RegExp('<texture\\s+name="' + skyName + '"\\s+file="([^"]+)"', 'i').exec(res);
      sky = (m ? m[1] : 'data/material/fx/skydome/skygradation.dds').replace(/\\/g, '/').replace(/^data\//i, '').toLowerCase();
    }
    const at = (hour) => {
      const t = own != null ? own : hour;
      const c = (slot) => blendWeather(tables, slot, t, w);
      const a = Math.fround(Math.fround(Math.fround(t) * 3.14159) * 2);
      const d = fixed ? [0.4, -1, 0.4] : [-Math.sin(a), -1.3333558, -Math.cos(a)];
      const why = (fixed ? 'fixed sky' : rgn.skyHours != null ? 'the region\'s sky time' : 'clear, sky time ' + t.toFixed(3)) + ' (' + names[0] + ')';
      return Object.assign(d3dLight(c(0), c(1), d, why), { global: c(3).map((x) => x / 255), sky: c(12).map((x) => x / 255), t });
    };
    return { indoor: false, own, sky, at };
  }
  // The main light at noon (or the region's own time), as before the time of day.
  async function regionLight(packs, folder) {
    const atm = await regionAtmosphere(packs, folder);
    return atm ? atm.at(0.5) : null;
  }

  // A sky gradation (material/fx/skydome/skygradation*.dds: 16 x 32, uncompressed RGB, a column for
  // each of the timetables' 16 keys of the day, the zenith at the top row): { w, h, px: RGBA }, or null.
  function readGradation(d) {
    if (!d || d.length < 128 || String.fromCharCode(d[0], d[1], d[2], d[3]) !== 'DDS ') return null;
    const v = new DataView(d.buffer, d.byteOffset, d.byteLength);
    const head = v.getUint32(8, true), h = v.getUint32(12, true), w = v.getUint32(16, true);
    const pf = v.getUint32(80, true), bits = v.getUint32(88, true), bpp = bits >> 3;
    if (!(pf & 0x40) || (bits !== 24 && bits !== 32) || !w || !h) return null;
    const pitch = (head & 0x8) && v.getUint32(20, true) >= w * bpp ? v.getUint32(20, true) : w * bpp;
    if (128 + pitch * (h - 1) + w * bpp > d.length) return null;
    // Each channel by its mask (the shift: the mask's lowest set bit).
    const masks = [92, 96, 100].map((o) => v.getUint32(o, true)), shift = masks.map((m) => (m ? 31 - Math.clz32(m & -m) : 0));
    const px = new Uint8Array(w * h * 4);
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const o = 128 + y * pitch + x * bpp;
        const p = d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (bpp === 4 ? d[o + 3] << 24 : 0);
        const q = (y * w + x) * 4;
        for (let c = 0; c < 3; c++) px[q + c] = masks[c] ? ((p & masks[c]) >>> shift[c]) & 255 : 0;
        px[q + 3] = 255;
      }
    }
    return { w, h, px };
  }

  // The sky as the client draws it (Renderer2 CRendererContext::_RenderSkySimple, CSkydome): a dome
  // of 17 rings of 16 points around the camera, its radius the far plane. Ring c is at the angle F(c)
  // (FUN_100c8886: -90 to -63.75 degrees for c below 8, 60 to 90 degrees from 8 on), its points at
  // x, z = R cos F(c) (sin, cos of s x 22.5 degrees) and the height R (sin F(c) - sin(+-60 degrees))
  // - 0.08 R (FUN_100d1edd): a flat lens whose ring 8, the horizon, lies 0.5 R out and 9 degrees down.
  // The gradation's coordinates (BuildBright, FUN_100d213d): u the sky time + half a texel, one value
  // for the whole dome; v = 1 - c / 16 + 1 / 32 (the zenith 0.03, ring 8 0.53, below it the white
  // rows). Drawn first, behind everything, with the Sky color as the texture factor (its state,
  // rs_skydome_first, is built into the client: taken here as the gradation times Sky). The clouds
  // (the noise textures, the Cloud and CloudShade colors, rs_skydome_second) and stars aren't drawn.
  // { mesh, mat, texture, w: the gradation's width }.
  function skyDome(T, img, radius) {
    const pos = [], vs = [], index = [];
    const F = (c) => (c < 8 ? c * 0.125 * 0.5236032 - 1.5708 : (c - 8) * 0.125 * 0.5236032 + 1.0471967);
    for (let c = 0; c <= 16; c++) {
      const f = F(c), r = Math.cos(f), y = Math.sin(f) - Math.sin(c < 8 ? -1.0471967 : 1.0471967) - 0.08;
      for (let s = 0; s < 16; s++) {
        const a = s * 0.125 * 3.14159;
        pos.push(radius * r * Math.sin(a), radius * y, radius * r * Math.cos(a));
        vs.push(1 - c * 0.0625 + 0.03125);
      }
    }
    // FUN_100c88ed's triangles: each ring to the next, round the 16 points.
    for (let c = 0; c < 16; c++) {
      for (let s = 0; s < 16; s++) {
        const a = c * 16 + s, b = c * 16 + (s + 1) % 16;
        index.push(a, a + 16, b + 16, a, b + 16, b);
      }
    }
    const g = new T.BufferGeometry();
    g.setAttribute('position', new T.Float32BufferAttribute(pos, 3));
    g.setAttribute('skyV', new T.Float32BufferAttribute(vs, 1));
    g.setIndex(index);
    const texture = new T.DataTexture(img.px, img.w, img.h);
    texture.wrapS = T.RepeatWrapping; texture.wrapT = T.ClampToEdgeWrapping;
    texture.magFilter = texture.minFilter = T.LinearFilter; texture.generateMipmaps = false;
    texture.flipY = false;
    texture.needsUpdate = true;
    const mat = new T.ShaderMaterial({
      uniforms: { map: { value: texture }, u: { value: 0.5 + 0.5 / img.w }, tint: { value: new T.Vector3(1, 1, 1) } },
      vertexShader: 'attribute float skyV;\nvarying float vV;\nvoid main() {\n vV = skyV;\n gl_Position = projectionMatrix * modelViewMatrix * vec4( position, 1.0 );\n}',
      fragmentShader: 'uniform sampler2D map;\nuniform float u;\nuniform vec3 tint;\nvarying float vV;\nvoid main() {\n gl_FragColor = vec4( texture2D( map, vec2( u, vV ) ).rgb * tint, 1.0 );\n}',
      side: T.DoubleSide, depthTest: false, depthWrite: false,
    });
    const mesh = new T.Mesh(g, mat);
    mesh.frustumCulled = false;
    mesh.renderOrder = -1e9;
    mesh.name = 'sky';
    return { mesh, mat, texture, w: img.w };
  }
  const rgb = (c) => [(c >>> 16) & 255, (c >>> 8) & 255, c & 255];
  function d3dLight(main, ambient, dir, why) {
    const n = Math.hypot(dir[0], dir[1], dir[2]) || 1, d = dir.map((x) => x / n);
    // A light from below or level would divide by zero or less in the client: no diffuse here.
    const k = d[1] < 0 ? 0.5 / -d[1] : 0;
    return { ambient: ambient.map((c) => c / 255 * 0.25), diffuse: main.map((c) => c / 255 * k), toward: [-d[0], -d[1], d[2]], why };
  }
  // A timetable's color (slot, sky time t) as the client samples it (Renderer2 FUN_1008947b, read in
  // the machine code): 16 keys a day, slot s key k at byte (s x 16 + k) x 3 (R, G, B); pos = 16t
  // (wrapped), key = trunc(pos), the next key after it (key 0 after 15), f = trunc((pos - key) x 255),
  // each channel a + ((b - a) x f >> 8). No table: white.
  function sampleTable(d, slot, t) {
    if (!d || d.length < (slot + 1) * 48) return [255, 255, 255];
    let pos = Math.fround(16 * t);
    while (pos < 0) pos += 16;
    while (pos >= 16) pos -= 16;
    const k = Math.trunc(pos), n = k < 15 ? k + 1 : 0, f = Math.trunc((pos - k) * 255) & 255;
    return [0, 1, 2].map((c) => { const a = d[(slot * 16 + k) * 3 + c], b = d[(slot * 16 + n) * 3 + c]; return a + (((b - a) * f) >> 8); });
  }
  // Weather below 1: the first two tables, blended by trunc(w x 255) the same way (Renderer2 FUN_10089615).
  function blendWeather(tables, slot, t, w) {
    const a = sampleTable(tables[0], slot, t), b = sampleTable(tables[1], slot, t), f = Math.trunc(Math.max(0, w) * 255) & 255;
    return a.map((x, c) => x + (((b[c] - x) * f) >> 8));
  }
  // What the main light needs of a .rgn (Standard IRegion::LoadRegionInfo, retail @1017AEFF, then
  // Pleione CRegion::LoadRegionRenderData): u32 version (102 on), u32 size, u32 id, u32 group, name,
  // u32, u8, u32 area count, 52 bytes, u32 creation type, u32 scene type (100 indoor, 200 outdoor),
  // u32, a string, u32 main light color, u32 ambient color (0xAARRGGBB), f32 x 3 light direction,
  // u32 global, u32 shadow color, u8, u32, f32 x 3, two strings, f32 x 3, the area names, from
  // version 103 the region's variation file, then the render data (u8, f32 x 2, u8, u32, u8, f32 x 2)
  // and its XML, whose root may say useskytime="true" skytime="hours". Null when unreadable.
  // { id, indoor, light, ambient (0xAARRGGBB), dir, variation, skyHours }.
  function readRegionLight(d) {
    if (!d || d.length < 16) return null;
    try {
      const r = new Reader(d), version = r.u32();
      if (version < 102) return null;
      r.u32(); const id = r.u32(); r.u32(); r.str(); r.u32(); r.u8();
      const areas = r.u32(); r.p += 52;
      r.u32(); const scene = r.u32(); r.u32(); r.str();
      const out = { id, indoor: scene === 100, light: r.u32(), ambient: r.u32(), dir: r.fs(3), skyHours: null };
      try {
        r.p += 8 + 1 + 4 + 12; r.str(); r.str(); r.p += 12;
        for (let i = 0; i < areas; i++) r.str();
        if (version >= 103) out.variation = r.str().trim();
        r.p += 1 + 8 + 1 + 4 + 1 + 8 + 4;
        const xml = new TextDecoder('utf-16le').decode(d.subarray(r.p, d.length - ((d.length - r.p) & 1))).replace(/<!--[\s\S]*?-->/g, '');
        const top = /<(?![!?])[^>]+>/.exec(xml), tag = top ? top[0] : '';
        const hours = /\sskytime\s*=\s*"([^"]*)"/i.exec(tag);
        if (/\suseskytime\s*=\s*"true"/i.test(tag) && hours && Number.isFinite(+hours[1])) out.skyHours = +hours[1];
      } catch (e) { /* no render data: the clock's time */ }
      return out;
    } catch (e) { return null; }
  }

  // Where players arrive. An arrival is an area event with a name and a box (type 13 nearly always,
  // type 1 for a few: Tir Chonaill's moongate and tutorial exits) that something sends players to:
  //   db/portal.xml          each portal's event_zone "Region/Area/Event": where a moongate or a
  //                          teleport lands (a town's square: Uladh_main/town_TirChonaill/
  //                          TirChonaill_Spawn_A, a dungeon lobby's Outer_Spawn).
  //   db/regionlinkinfo.xml  every door between regions: <portal target_regionid exitid exit_x
  //                          exit_z>; exitid is the arrival event's 64-bit id in the target region
  //                          and exit_x, exit_z its position (x, y on the ground).
  // { zones: Set of "region/area/event" (lower case), links: target region id -> [{ id, x, y }] }.
  async function arrivalInfo(packs) {
    return packs.once('arrivals', async () => {
      const text = async (n) => (root.GAME_DATA && root.GAME_DATA.files && root.GAME_DATA.files[n]) || await packs.text(n) || '';
      const zones = new Set(), links = new Map();
      for (const m of (await text('db/portal.xml')).matchAll(/<event_zone\b[^>]*\bname="([^"]+)"/g)) zones.add(m[1].toLowerCase());
      for (const m of (await text('db/regionlinkinfo.xml')).matchAll(/<portal\b([^>]*)>/g)) {
        const a = {};
        for (const k of m[1].matchAll(/(\w+)="([^"]*)"/g)) a[k[1]] = k[2];
        const t = +a.target_regionid;
        if (!t) continue;
        let id = '';
        try { if (/^\d+$/.test(a.exitid || '') && a.exitid !== '0') id = BigInt(a.exitid).toString(16).padStart(16, '0'); } catch (e) { id = ''; }
        if (!links.has(t)) links.set(t, []);
        links.get(t).push({ id, x: +a.exit_x, y: +a.exit_z });
      }
      return { zones, links };
    });
  }

  // ======================================================================================
  // NPCs and monsters
  // ======================================================================================
  // Who stands in a region, from the wiki's own data (window.GAME_SOURCES, sources.js), when the page
  // has it:
  //   regions[id].np  NPCs: [npc, x, y, place, event, dir, look]; looks[look] = [race, [height, fat,
  //                   upper, lower], [face item, skin color, eye type, eye color, mouth type], [hair item,
  //                   color], [[item, pocket, color 1, 2, 3, figure]], motion, [body color 1, 2, 3]].
  //                   An event NPC (event 1) stands only while its event runs: left out.
  //   regions[id].s   monster spawns: [race, count, respawn min, max, place, when, x, y, w, h, angle]:
  //                   `count` of the race at once, each at a random spot in the spawn area's box (w x h,
  //                   its first axis `angle` degrees from +x toward +y, centred on x, y), as the server
  //                   places them. The spots are random in the game too: here they're seeded by the
  //                   region and the spawn, so a visit shows the same ones each time.
  //   raceColors[race] a monster's body colors: options [c1, c2, c3 (, skin, eye)], one picked at random
  //                   per monster (each as likely); '' for a color the option doesn't set.
  // [{ kind: 'npc' | 'mob' | 'boss', id (npc id or race id), x, y, dir (radians, npc.xml's), when (a boss's),
  // spec (makeCreature's) }].
  function creatureList(regionId) {
    const S = root.GAME_SOURCES, r = S && S.regions && S.regions[String(regionId)];
    if (!r) return [];
    const out = [], seen = new Set();
    for (const [npc, x, y, , event, dir, look] of r.np || []) {
      const L = event || look == null || look < 0 ? null : S.looks && S.looks[look];
      // The same NPC listed again on the same spot (Bebhinn is three times in the bank) stands once.
      if (!L || seen.has(npc + '@' + x + ',' + y)) continue;
      seen.add(npc + '@' + x + ',' + y);
      const [race, sc, face, hair, items, motion, body] = L;
      const equipment = (items || []).map(([id, pocket, c1, c2, c3, figure]) => ({ id: String(id), pocket, colors: [gameHex(c1), gameHex(c2), gameHex(c3)], figure: figure || 0 }));
      if (hair && hair[0]) equipment.push({ id: String(hair[0]), pocket: 4, colors: [gameHex(hair[1]), null, null] });
      const colors = (body || []).map(gameHex);
      out.push({ kind: 'npc', id: npc, x, y, dir: +dir || 0, spec: { race: String(race), equipment, colors: colors.some(Boolean) ? colors : null,
        proportions: sc && sc.length === 4 ? { height: sc[0], fatness: sc[1], upper: sc[2], lower: sc[3] } : null,
        face: face && face[0] ? { item: String(face[0]), skinIndex: face[1], eyeType: face[2], eyeColor: face[3], mouthType: face[4] } : null,
        hair: hair ? gameHex(hair[1]) : null, motion: motion ? String(motion).replace(/\.ani$/i, '') : null } });
    }
    // A monster's look, as the server makes a new one: its race, one of its color options
    // (raceColors), its height a random value in the race's range with fatness, upper and lower body 1
    // (raceSizes: [min, max]; a field boss's range makes it big), and a start in its idle loop. The
    // height is one of five evenly spaced across the range (random in the game too): a herd shares at
    // most five models (makeCreature shares a model per look). It scales the whole monster (uniform):
    // no per-joint factors, which would shrink a big monster's head (viewer3d.js convertRace).
    const monster = (race, rand) => {
      const options = (S.raceColors && S.raceColors[String(race)]) || [], size = S.raceSizes && S.raceSizes[String(race)];
      const o = options.length ? options[rand(options.length)] : null, colors = o ? o.slice(0, 3).map(gameHex) : null;
      return { race: String(race), phase: rand(4000), colors: colors && colors.some(Boolean) ? colors : null,
        skinIndex: o && o[3] != null && o[3] >= 0 ? o[3] : null, eyeColor: o && o[4] != null && o[4] >= 0 ? o[4] : null,
        proportions: size ? { height: +(size[0] + (size[1] - size[0]) * rand(5) / 4).toFixed(4), fatness: 1, upper: 1, lower: 1, uniform: true } : null };
    };
    (r.s || []).forEach(([race, count, , , , , cx, cy, w, h, angle], k) => {
      if (!race || !(count > 0)) return;
      const rand = rng((+regionId * 7919 + k * 104729) >>> 0), u = () => rand(1e6) / 1e6 - 0.5;
      const a = (+angle || 0) * Math.PI / 180, ca = Math.cos(a), sa = Math.sin(a);
      for (let i = 0; i < count; i++) {
        const p = (+w || 0) * u(), q = (+h || 0) * u();
        out.push({ kind: 'mob', id: String(race), x: cx + p * ca - q * sa, y: cy + p * sa + q * ca, dir: rand(6283) / 1000, spec: monster(race, rand) });
      }
    });
    // Field bosses (regions[id].b: [{ r: races that appear together, w: when (in words), ev: a server
    // event it needs, z: [[x, y, place]] where it may appear }]): the group at every spot it may
    // appear at, the first race on the spot and the others around it. One that needs a server event
    // is left out, like event NPCs; the same group listed again for the same spot stands once.
    const bossSeen = new Set();
    (r.b || []).forEach((b, k) => {
      if (b.ev || !(b.r || []).length) return;
      (b.z || []).forEach(([bx, by], j) => {
        const key = b.r.join(',') + '@' + bx + ',' + by;
        if (bossSeen.has(key)) return;
        bossSeen.add(key);
        const rand = rng((+regionId * 6151 + k * 7727 + j * 911) >>> 0);
        b.r.forEach((race, i) => {
          const a = i ? (i - 1) * 2 * Math.PI / Math.max(1, b.r.length - 1) : 0, d = i ? 260 : 0;
          out.push({ kind: 'boss', id: String(race), x: bx + d * Math.cos(a), y: by + d * Math.sin(a), dir: rand(6283) / 1000, when: b.w || '', spec: monster(race, rand) });
        });
      });
    });
    return out;
  }
  // A color as the server's files write it: hex, 6 digits or 8 with a top byte ahead of the color, or
  // shorter when its leading zeros were dropped ('535C' is 00535C). The color is the low 24 bits, as
  // the client takes a static color (the top byte picks palette and animated colors, which aren't
  // drawn); '0' is black, as in the game. '' (not set) is none.
  function gameHex(c) {
    const s = String(c == null ? '' : c).trim();
    if (!/^[0-9a-f]{1,8}$/i.test(s)) return null;
    return '#' + s.padStart(8, '0').slice(-6).toLowerCase();
  }

  // out = a x b, two row-major game matrices (propMatrix's layout), as a THREE.Matrix4 (column-major).
  function rowProduct(out, a, b) {
    const e = out.elements;
    for (let r = 0; r < 4; r++) {
      for (let c = 0; c < 4; c++) e[c * 4 + r] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    }
    return out;
  }

  // A prop's placement in the game's space (x, height, y): turned by its direction + 90 degrees about
  // the up axis (local x, z on the ground), scaled, then moved to its position. Found by fitting the
  // props' stored bounding boxes and the terrain blocks to the planes that use them.
  function propMatrix(p) {
    const a = p.dir + Math.PI / 2, c = Math.cos(a), s = Math.sin(a), k = p.scale || 1;
    // Row-major 4 x 4: world = M * [lx, ly, lz, 1]; world x = c*lx - s*lz, y (height) = ly, z = s*lx + c*lz.
    return [c * k, 0, -s * k, p.pos[0], 0, k, 0, p.pos[2], s * k, 0, c * k, p.pos[1], 0, 0, 0, 1];
  }

  // ======================================================================================
  // The view: full screen, free flight
  // ======================================================================================

  const CSS = `
.mwr{position:fixed;inset:0;z-index:2147483000;background:#9cc3e6;color:#fff;font:13px/1.45 system-ui,-apple-system,"Segoe UI",sans-serif;user-select:none}
.mwr canvas{position:absolute;inset:0;width:100%;height:100%;display:block;cursor:url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='24' height='24'%3E%3Cpath d='M12 2v7M12 15v7M2 12h7M15 12h7' stroke='black' stroke-width='4' stroke-linecap='round'/%3E%3Cpath d='M12 2v7M12 15v7M2 12h7M15 12h7' stroke='%23ff2a2a' stroke-width='2' stroke-linecap='round'/%3E%3Ccircle cx='12' cy='12' r='1.8' fill='%23ff2a2a' stroke='black'/%3E%3C/svg%3E") 12 12,crosshair}
.mwr-head{position:absolute;z-index:2;left:12px;right:12px;top:12px;display:flex;align-items:flex-start;justify-content:space-between;gap:10px;pointer-events:none}
.mwr-left,.mwr-right{display:flex;flex-direction:column;gap:8px;min-width:0;pointer-events:none}
.mwr-right{align-items:flex-end;flex:0 0 auto}
.mwr-title,.mwr-top,.mwr-pop,.mwr-pos{background:rgba(14,18,26,.66);-webkit-backdrop-filter:blur(10px) saturate(1.2);backdrop-filter:blur(10px) saturate(1.2);border:1px solid rgba(255,255,255,.12);box-shadow:0 6px 22px rgba(0,0,0,.28)}
.mwr-title{display:flex;align-items:center;gap:6px;min-width:0;max-width:100%;height:40px;padding:0 5px 0 16px;border-radius:999px;pointer-events:auto;align-self:flex-start}
.mwr-title b{font-size:15px;font-weight:650;letter-spacing:.01em;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.mwr-top{display:flex;align-items:center;gap:2px;height:40px;padding:0 5px;border-radius:999px;pointer-events:auto}
.mwr-layers{display:flex;gap:2px}
.mwr-sep{width:1px;height:20px;margin:0 5px;background:rgba(255,255,255,.16)}
.mwr-chip,.mwr-ib{display:inline-flex;align-items:center;justify-content:center;gap:7px;height:30px;border:0;border-radius:999px;background:transparent;color:rgba(255,255,255,.6);font:500 13px/1 system-ui,-apple-system,"Segoe UI",sans-serif;cursor:pointer;white-space:nowrap;transition:background .15s,color .15s}
.mwr-chip{padding:0 12px 0 10px}
.mwr-ib{width:30px;padding:0;color:rgba(255,255,255,.85)}
.mwr-chip:hover,.mwr-ib:hover{background:rgba(255,255,255,.1);color:#fff}
.mwr-chip[aria-pressed="true"]{background:rgba(255,255,255,.16);color:#fff}
.mwr-chip[aria-pressed="true"] svg{color:#a9bdff}
.mwr-ib[aria-expanded="true"]{background:rgba(255,255,255,.16);color:#fff}
.mwr-chip:focus-visible,.mwr-ib:focus-visible,.mwr-pop select:focus-visible{outline:2px solid #a9bdff;outline-offset:1px}
.mwr-pop{min-width:230px;max-width:min(320px,calc(100vw - 24px));padding:12px 14px;border-radius:14px;font-size:12.5px;line-height:1.4;pointer-events:auto}
.mwr-pop[hidden]{display:none}
.mwr-pop>b{display:block;margin-bottom:9px;font-size:13px;font-weight:650}
.mwr-help dl{display:grid;grid-template-columns:auto 1fr;gap:7px 16px;margin:0;align-items:center}
.mwr-help dt{white-space:nowrap;opacity:.75}
.mwr-help dd{margin:0}
.mwr-help p{margin:10px 0 0;opacity:.7}
.mwr-pop kbd{display:inline-block;min-width:12px;padding:0 6px;margin-right:3px;border-radius:5px;background:rgba(255,255,255,.12);border:1px solid rgba(255,255,255,.2);border-bottom-width:2px;font:600 11px/1.6 system-ui,sans-serif;text-align:center;color:#fff}
.mwr-settings label{display:flex;align-items:center;justify-content:space-between;gap:14px}
.mwr-settings select{font:inherit;color:#fff;background:rgba(255,255,255,.1);border:1px solid rgba(255,255,255,.2);border-radius:8px;padding:5px 8px;cursor:pointer}
.mwr-settings option{color:#000}
.mwr-time{display:flex;flex-direction:column;gap:7px;margin-top:12px;padding-top:11px;border-top:1px solid rgba(255,255,255,.12)}
.mwr-time-h{display:flex;align-items:baseline;justify-content:space-between;gap:14px}
.mwr-time-v{font-weight:600;font-variant-numeric:tabular-nums}
.mwr-time input{width:100%;margin:0;accent-color:#a9bdff;cursor:pointer}
.mwr-time.off .mwr-time-h,.mwr-time.off input{opacity:.45}
.mwr-time.off input{cursor:default}
.mwr-time-n{opacity:.7;font-size:12px}
.mwr-pop input:focus-visible{outline:2px solid #a9bdff;outline-offset:2px}
.mwr-pos{position:absolute;left:12px;bottom:12px;padding:6px 12px;border-radius:999px;font-size:12px;pointer-events:none;font-variant-numeric:tabular-nums}
@media (max-width:900px){.mwr-chip .t{display:none}.mwr-chip{width:32px;padding:0}}
@media (max-width:520px){.mwr-title{padding-left:12px}.mwr-title b{max-width:34vw}.mwr-sep{margin:0 2px}}
.mwr-msg{position:absolute;z-index:1;inset:0;display:flex;flex-direction:column;gap:12px;align-items:center;justify-content:center;text-align:center;padding:24px;background:rgba(10,14,20,.72);font-size:15px}
.mwr-msg p{margin:0;max-width:460px}
.mwr-msg small{opacity:.75}
.mwr-msg button{font:inherit;cursor:pointer;padding:7px 16px;border-radius:8px;border:0;background:#4f6bed;color:#fff}
.mwr-bar{width:min(320px,70vw);height:6px;border-radius:3px;background:rgba(255,255,255,.2);overflow:hidden}
.mwr-bar i{display:block;height:100%;width:0;background:#fff;transition:width .2s}
.mwr-cross{position:absolute;left:50%;top:50%;width:6px;height:6px;margin:-3px 0 0 -3px;border-radius:50%;background:#ff2a2a;box-shadow:0 0 0 1px #000;pointer-events:none;display:none}
.mwr.locked .mwr-cross{display:block}
.mwr-map{position:absolute;z-index:2;display:flex;flex-direction:column;border-radius:14px;background:rgba(14,18,26,.72);-webkit-backdrop-filter:blur(10px) saturate(1.2);backdrop-filter:blur(10px) saturate(1.2);border:1px solid rgba(255,255,255,.12);box-shadow:0 6px 22px rgba(0,0,0,.3)}
.mwr-map-h{flex:0 0 26px;display:flex;align-items:center;justify-content:space-between;gap:6px;padding:0 3px 0 12px;cursor:move;font-size:12px;font-weight:600;white-space:nowrap;overflow:hidden}
.mwr-map-h span{opacity:.8;overflow:hidden;text-overflow:ellipsis}
.mwr-map-h button{display:inline-flex;align-items:center;justify-content:center;width:22px;height:22px;padding:0;border:0;border-radius:999px;background:none;color:rgba(255,255,255,.8);cursor:pointer}
.mwr-map-h button:hover{background:rgba(255,255,255,.12);color:#fff}
.mwr-map-pic{position:relative;flex:1;margin:0 6px 6px;border-radius:9px;overflow:hidden;cursor:crosshair;background:#000}
.mwr-map-pic img{display:block;width:100%;height:100%;pointer-events:none;user-select:none}
.mwr-map-pic .figmap,.mwr-map-pic .figbox{display:block;width:100%;height:100%;margin:0;border:0;border-radius:0}
.mwr-map-pic .figbox img{cursor:crosshair}
.mwr-map-pic .mark{cursor:crosshair}
.mwr-map-me{position:absolute;z-index:5;width:0;height:0;pointer-events:none}
.mwr-map-me::before{content:'';position:absolute;left:-7px;top:-10px;border-left:7px solid transparent;border-right:7px solid transparent;border-bottom:18px solid #ff2a2a;filter:drop-shadow(0 0 1.5px #000)}
.mwr-map-r{position:absolute;z-index:1}
.mwr-map-r.n,.mwr-map-r.s{left:10px;right:10px;height:10px;cursor:ns-resize}.mwr-map-r.n{top:-5px}.mwr-map-r.s{bottom:-5px}
.mwr-map-r.e,.mwr-map-r.w{top:10px;bottom:10px;width:10px;cursor:ew-resize}.mwr-map-r.e{right:-5px}.mwr-map-r.w{left:-5px}
.mwr-map-r.ne,.mwr-map-r.nw,.mwr-map-r.se,.mwr-map-r.sw{width:16px;height:16px}
.mwr-map-r.ne{top:-6px;right:-6px;cursor:nesw-resize}.mwr-map-r.sw{bottom:-6px;left:-6px;cursor:nesw-resize}.mwr-map-r.nw{top:-6px;left:-6px;cursor:nwse-resize}.mwr-map-r.se{bottom:-6px;right:-6px;cursor:nwse-resize}
.mwr-tag{position:absolute;z-index:1;padding:3px 9px;border-radius:7px;background:rgba(10,14,20,.72);font-size:12.5px;font-weight:600;white-space:nowrap;pointer-events:none}
.mwr-card{position:absolute;z-index:2;display:flex;flex-direction:column;gap:6px;min-width:170px;max-width:240px;padding:10px 34px 10px 12px;border-radius:10px;background:rgba(10,14,20,.86);box-shadow:0 4px 18px rgba(0,0,0,.35)}
.mwr-card b{font-size:14px}
.mwr-card span{opacity:.75;font-size:12px}
.mwr-card button{font:inherit;cursor:pointer;padding:5px 10px;border-radius:7px;border:0;background:#4f6bed;color:#fff;align-self:flex-start}
.mwr-card button.x{position:absolute;right:6px;top:6px;padding:0 7px;background:none;font-size:18px;line-height:1.2}
html.mwr-lock,html.mwr-lock body{overflow:hidden!important}
`;

  const el = (tag, attrs, ...kids) => {
    const e = document.createElement(tag);
    Object.entries(attrs || {}).forEach(([k, v]) => (k === 'text' ? (e.textContent = v) : k === 'html' ? (e.innerHTML = v) : k.startsWith('on') ? (e[k] = v) : e.setAttribute(k, v)));
    kids.forEach((k) => e.append(k));
    return e;
  };

  function open(region, options) {
    options = options || {};
    if (!document.getElementById('mwr-style')) document.head.append(el('style', { id: 'mwr-style', text: CSS }));
    const box = el('div', { class: 'mwr', role: 'dialog', 'aria-label': (options.title || region) + ' in 3D' });
    const pos = el('div', { class: 'mwr-pos' });
    const msg = el('div', { class: 'mwr-msg' });
    // Top left: the region's name and ? (the controls, a popover that opens by itself the first time).
    // Top right, one toolbar: the Show switches (RegionView.showBar fills .mwr-layers) and Map, then
    // settings (the frame rate and the time of day, added in start) and Close. A popover closes on a click elsewhere.
    const helpBtn = el('button', { type: 'button', class: 'mwr-ib', title: 'Controls (H)', 'aria-label': 'Controls', 'aria-expanded': 'false', html: ICON.help });
    const help = el('div', { class: 'mwr-pop mwr-help', role: 'dialog', 'aria-label': 'Controls', html: HELP });
    const setBtn = el('button', { type: 'button', class: 'mwr-ib', title: 'Settings', 'aria-label': 'Settings', 'aria-expanded': 'false', html: ICON.gear });
    const settings = el('div', { class: 'mwr-pop mwr-settings', role: 'dialog', 'aria-label': 'Settings' }, el('b', { text: 'Settings' }));
    const close = el('button', { type: 'button', class: 'mwr-ib mwr-close', title: 'Close (Esc)', 'aria-label': 'Close', html: ICON.close });
    const top = el('div', { class: 'mwr-top', role: 'toolbar', 'aria-label': '3D view' }, el('div', { class: 'mwr-layers', role: 'group', 'aria-label': 'Show' }), el('span', { class: 'mwr-sep' }), setBtn, close);
    box.append(el('div', { class: 'mwr-head' },
      el('div', { class: 'mwr-left' }, el('div', { class: 'mwr-title' }, el('b', { text: options.title || region }), helpBtn), help),
      el('div', { class: 'mwr-right' }, top, settings)), pos, el('div', { class: 'mwr-cross' }), msg);
    document.body.append(box);
    document.documentElement.classList.add('mwr-lock');
    let fps = null, clock = null;
    const pops = [[helpBtn, help], [setBtn, settings]];
    const pop = (btn, panel, open) => { panel.hidden = !open; btn.setAttribute('aria-expanded', String(open)); };
    pops.forEach(([btn, panel]) => { pop(btn, panel, false); btn.onclick = () => { const open = panel.hidden; pops.forEach(([b, p]) => pop(b, p, false)); pop(btn, panel, open); if (panel === help) helpSeen(); }; });
    box.addEventListener('pointerdown', (e) => { for (const [btn, panel] of pops) if (!panel.hidden && !panel.contains(e.target) && !btn.contains(e.target)) pop(btn, panel, false); }, true);
    // The controls show by themselves on the first visit (kept in the browser), then only on ?.
    if (!helpSeen(true)) pop(helpBtn, help, true);
    let view = null, closed = false;
    const say = (text, ...kids) => {
      msg.style.display = '';
      msg.innerHTML = '';
      if (text) msg.append(el('p', { text }));
      kids.forEach((k) => msg.append(k));
    };
    const done = (how) => {
      if (closed) return;
      closed = true;
      if (view) view.dispose();
      view = null;
      if (fps) fps.release();
      box.remove();
      document.documentElement.classList.remove('mwr-lock');
      document.removeEventListener('keydown', onKey, true);
      root.removeEventListener('popstate', onPop);
      // Closed some other way than the browser's Back: drop the history entry the view added.
      if (how !== 'back' && history.state && history.state.mwr) history.back();
      if (options.onClose) options.onClose();
    };
    // The browser's Back closes the view: it adds a history entry for the page it's on (same address,
    // so the page underneath doesn't change), and leaving that entry closes it.
    const onPop = () => done('back');
    try { history.pushState({ mwr: 1 }, '', location.href); root.addEventListener('popstate', onPop); } catch (e) { /* no history (sandboxed) */ }
    // Leaving for a page (an NPC's or a monster's card): close, then go there once the Back that drops
    // the view's history entry has happened (going first, that Back would undo it).
    const go = (href) => {
      const there = () => { location.hash = String(href).replace(/^#?/, '#'); };
      if (history.state && history.state.mwr) { root.addEventListener('popstate', there, { once: true }); done(); } else { done(); there(); }
    };
    // Esc leaves the mouse look first (the browser does that), then closes.
    const onKey = (e) => {
      if (e.target && /input|select|textarea/i.test(e.target.tagName) && e.key !== 'Escape') return;
      if (e.key === 'Escape' && pops.some(([, p]) => !p.hidden)) { e.preventDefault(); pops.forEach(([b, p]) => pop(b, p, false)); return; }
      if ((e.key === 'h' || e.key === 'H' || e.key === '?') && !e.ctrlKey && !e.altKey && !e.metaKey) { helpBtn.click(); return; }
      if (e.key === 'Escape' && !document.pointerLockElement) { e.preventDefault(); done(); }
    };
    document.addEventListener('keydown', onKey, true);
    close.onclick = done;
    close.focus();

    const explain = () => el('small', { text: 'The 3D view reads the region straight from your game\'s files on this computer. Nothing is uploaded or changed.' });
    async function begin() {
      if (!root.DecompressionStream || !V()) { say('Your browser can\'t show the 3D view. Use a current Chrome, Edge, Firefox or Safari.'); return; }
      say('Loading...');
      const A = V().access;
      let state;
      try { state = await A.state(); } catch (e) { state = 'choose'; }
      if (closed) return;
      if (state === 'ready') return start();
      if (state === 'allow') return say('Your browser needs your OK to read the game\'s files again.', el('button', { text: 'Allow', onclick: () => act(A.allow) }), explain());
      chooser();
    }
    // The same folder access as the 3D models (viewer3d.js): a kept folder where the browser has
    // showDirectoryPicker, else the package folder picked with <input webkitdirectory>.
    function chooser(problem) {
      const A = V().access, pre = problem ? problem + ' ' : '';
      if (A.canChoose ? A.canChoose() : root.showDirectoryPicker) {
        say(pre + 'To walk around regions, choose your Mabinogi folder (the one with Client.exe and the package folder) once. Your browser remembers it.',
          el('button', { text: problem ? 'Choose again' : 'Choose your Mabinogi folder', onclick: () => act(A.choose) }), explain());
        return;
      }
      const input = el('input', { type: 'file', webkitdirectory: '', multiple: '' });
      input.onchange = () => act(() => A.useFiles(input.files).then(() => true, () => false));
      say(pre + 'To walk around regions, choose the package folder inside your Mabinogi folder. Your browser may say it\'s uploading the files; they stay on this computer.',
        input, explain());
    }
    async function act(fn) {
      let ok = false;
      try { ok = await fn(); } catch (e) { if (e && e.name === 'AbortError') return; }
      if (closed) return;
      if (ok) start(); else chooser('That folder has no package folder with .pack files.');
    }
    async function start() {
      const bar = el('div', { class: 'mwr-bar' }, el('i'));
      say('Loading the region...', bar);
      try {
        const T = await V().core.ensureThree();
        const packs = await V().access.packs();
        if (closed) return;
        if (!fps) { fps = V().frameRate.picker(); settings.append(fps.label); }
        if (!clock) { clock = timeControl((h) => { if (view) view.setHour(h); }); settings.append(clock.row); }
        view = new RegionView(T, box, packs, region, Object.assign({}, options, { open: go, hour: clock.hour }), {
          progress: (f, text) => { bar.firstChild.style.width = Math.round(f * 100) + '%'; if (text) msg.querySelector('p').textContent = text; },
          ready: () => { msg.style.display = 'none'; },
          pos: (text) => { pos.textContent = text; },
          fail: (text) => say(text),
          atmosphere: (a) => clock.applies(a),
        });
        await view.load();
      } catch (e) {
        if (closed) return;
        if (root.console) console.error('[MabiWikiRegion]', e);
        say('This region couldn\'t be loaded: ' + (e && e.message || e));
      }
    }
    begin();
    const api = { close: done, get view() { return view; } };
    return api;
  }
  // terrain_white / terrain_black / terrain_whiteback: filler ground, not drawn (see load).
  const FILLER = /^terrain_(white|black)/;
  // Standing eye height after a click (a human is about 170 game units tall).
  const EYE = 260;
  // NPCs and monsters (tickCreatures): shown within 6000 (60 m), the nearest 120 at most; up to 200
  // more are kept made but hidden for when the walker turns back.
  const CREATURE_NEAR = 6000, CREATURE_MAX = 120, CREATURE_KEEP = 200;
  // A creature's turn about the up axis from its direction (npc.xml's dir, radians), inside the world
  // group: the client's model yaw (the same turn props get, a quarter turn on from dir; the model's
  // front is -y). See viewer3d.js makeCreature.
  const creatureYaw = (dir) => -(dir + Math.PI / 2);
  // The top bar's Show switches (RegionView.showBar), kept in the browser for every region:
  // { npc, mob, boss, props }, all on unless switched off.
  const SHOW_KEY = 'wiki-3d-show';
  function showSettings() {
    const s = { npc: true, mob: true, boss: true, props: true };
    try { Object.assign(s, JSON.parse(localStorage.getItem(SHOW_KEY) || '{}')); } catch (e) { /* no storage: all on */ }
    for (const k of Object.keys(s)) s[k] = s[k] !== false;
    return s;
  }
  function saveShow(s) {
    try { localStorage.setItem(SHOW_KEY, JSON.stringify(s)); } catch (e) { /* kept for this visit only */ }
  }
  // The settings' Time of day: a slider over the day (0:00 to 24:00 in quarter hours), the hour
  // written as the game's clock writes it (12-hour, AM / PM), kept in the browser for every region
  // (TIME_KEY). Greyed out, with a word why, where the region keeps its own light (applies).
  // { row, hour, applies({ timed, indoor }) }; onChange(hour) as the slider moves.
  const TIME_KEY = 'wiki-3d-time';
  const clockText = (h) => {
    const m = Math.round(h * 60) % 1440, hh = Math.floor(m / 60);
    return ((hh + 11) % 12 + 1) + ':' + String(m % 60).padStart(2, '0') + (hh < 12 ? ' AM' : ' PM');
  };
  function timeControl(onChange) {
    let hour = 12;
    try { const v = parseFloat(localStorage.getItem(TIME_KEY)); if (isFinite(v) && v >= 0 && v <= 24) hour = v; } catch (e) { /* noon */ }
    const out = el('output', { class: 'mwr-time-v' });
    const range = el('input', { type: 'range', min: '0', max: '24', step: '0.25', value: String(hour), 'aria-label': 'Time of day' });
    const note = el('small', { class: 'mwr-time-n' });
    note.hidden = true;
    const row = el('div', { class: 'mwr-time' }, el('div', { class: 'mwr-time-h' }, el('span', { text: 'Time of day' }), out), range, note);
    const api = {
      row, hour,
      applies(a) {
        const on = !!(a && a.timed);
        range.disabled = !on;
        row.classList.toggle('off', !on);
        note.hidden = on;
        note.textContent = a && a.indoor ? 'Indoors, the light doesn\'t change with the time.' : 'The light here doesn\'t change with the time of day.';
      },
    };
    const show = () => { out.textContent = clockText(+range.value); range.setAttribute('aria-valuetext', out.textContent); };
    range.oninput = () => { show(); api.hour = +range.value; onChange(api.hour); };
    range.onchange = () => { try { localStorage.setItem(TIME_KEY, range.value); } catch (e) { /* this visit only */ } };
    show();
    return api;
  }
  // The header's icons (24 x 24 line drawings in the text color) and the controls' help.
  const svgIcon = (body, fill) => `<svg viewBox="0 0 24 24" width="17" height="17" fill="${fill ? 'currentColor' : 'none'}" stroke="${fill ? 'none' : 'currentColor'}" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false">${body}</svg>`;
  const ICON = {
    npc: svgIcon('<circle cx="12" cy="7.5" r="3.5"/><path d="M5 20.5c.8-4.2 3.6-6.5 7-6.5s6.2 2.3 7 6.5"/>'),
    mob: svgIcon('<circle cx="6.6" cy="10" r="2"/><circle cx="10.4" cy="6.4" r="2"/><circle cx="15.2" cy="6.8" r="2"/><circle cx="18.4" cy="11" r="2"/><path d="M8 18.2c0-3.2 2.3-5.9 4.9-5.9 2.4 0 4.3 2.2 4.3 4.7 0 2.4-2.1 3.6-4.4 3.1-2.6-.6-4.8 1.3-4.8-1.9z"/>', true),
    boss: svgIcon('<path d="M4 18.5h16M5 16 3.6 7.5 8.4 11 12 4.5l3.6 6.5 4.8-3.5L19 16z"/>'),
    props: svgIcon('<path d="M12 3.5 6.5 11h3L5.5 17h13l-4-6h3zM12 17v3.5"/>'),
    map: svgIcon('<path d="M9 4.5 3.5 6.5v13L9 17.5l6 2 5.5-2v-13L15 6.5zM9 4.5v13M15 6.5v13"/>'),
    gear: svgIcon('<path d="M4 7h9M17 7h3M4 17h3M11 17h9"/><circle cx="15" cy="7" r="2"/><circle cx="9" cy="17" r="2"/>'),
    help: svgIcon('<circle cx="12" cy="12" r="8.5"/><path d="M9.6 9.4a2.5 2.5 0 0 1 4.8.8c0 1.7-2.4 2.1-2.4 3.6M12 16.7v.1"/>'),
    close: svgIcon('<path d="M6.5 6.5l11 11M17.5 6.5l-11 11"/>'),
  };
  const HELP = '<b>Controls</b><dl>' + [
    ['Drag', 'Look around'], ['Click', 'Go to that spot'], ['<kbd>W</kbd><kbd>A</kbd><kbd>S</kbd><kbd>D</kbd>', 'Fly'],
    ['<kbd>Space</kbd> <kbd>Ctrl</kbd>', 'Up, down'], ['<kbd>Shift</kbd>', 'Faster'], ['Wheel', 'Flying speed'],
    ['<kbd>L</kbd>', 'Mouse look'], ['<kbd>M</kbd>', 'Map'], ['<kbd>H</kbd>', 'These controls'], ['<kbd>Esc</kbd>', 'Close'],
  ].map(([k, v]) => `<dt>${k}</dt><dd>${v}</dd>`).join('') + '</dl><p>Point at an NPC or a monster for its name; click it for its page.</p>';
  // Whether the controls were seen once (they open by themselves until then). peek: only look.
  function helpSeen(peek) {
    try { if (peek) return localStorage.getItem('wiki-3d-help') === '1'; localStorage.setItem('wiki-3d-help', '1'); } catch (e) { /* no storage */ }
    return true;
  }
  // The map panel (RegionView.mapPanel): its picture's width at first, at the least, and the title
  // bar's height (px); where it is, its size and whether it's open, kept in the browser for every region.
  const MAP_START = 300, MAP_MIN = 140, MAP_HEAD = 26, MAP_KEY = 'wiki-3d-map';
  function mapSettings() {
    try { return JSON.parse(localStorage.getItem(MAP_KEY) || '{}') || {}; } catch (e) { return {}; }
  }
  function saveMap(geo, open) {
    try { localStorage.setItem(MAP_KEY, JSON.stringify({ geo, open })); } catch (e) { /* kept for this visit only */ }
  }
  const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));

  // Vertex colors as the game's: twice the color (0x80 neutral), alpha left to the texture.
  function twiceColor(mat) {
    mat.onBeforeCompile = (s) => {
      s.fragmentShader = s.fragmentShader.replace('#include <color_fragment>',
        '#if defined( USE_COLOR_ALPHA )\n diffuseColor.rgb *= min( vColor.rgb * 2.0, vec3( 2.0 ) );\n#endif');
    };
    return mat;
  }
  // A prop part's material and the prop color a part takes: viewer3d.js's propMaterial and partColor.
  const partColor = (colormap, colors) => V().core.partColor(colormap, colors);

  // A vertex attribute the CPU doesn't need once it is on the GPU (normals, UVs, colors).
  function dropAfterUpload(a) {
    return a.onUpload(function () { this.array = null; });
  }
  // A texture's pixels, likewise (the GPU makes the mipmaps).
  function dropPixels(t) {
    t.onUpdate = () => { if (t.image) t.image = { data: null, width: t.image.width, height: t.image.height }; };
    return t;
  }

  class RegionView {
    constructor(T, box, packs, region, options, ui) {
      this.T = T; this.box = box; this.packs = packs; this.region = region; this.opts = options; this.ui = ui;
      // A logarithmic depth buffer: the far plane reaches across the whole region (no fog), and the
      // props standing on the ground still don't flicker through it.
      const r = this.renderer = new T.WebGLRenderer({ antialias: true, logarithmicDepthBuffer: true, preserveDrawingBuffer: !!options.test });
      r.outputColorSpace = 'srgb-linear';
      r.setPixelRatio(Math.min(2, root.devicePixelRatio || 1));
      box.insertBefore(r.domElement, box.firstChild);
      const sky = new T.Color().setRGB(0.61, 0.76, 0.9);
      this.scene = new T.Scene();
      this.scene.background = sky;
      this.camera = new T.PerspectiveCamera(60, 1, 10, 60000);
      // The scene's own lights: only for what isn't lit as the client lights it (the ground and the
      // terrain blocks take the region's main light instead, regionLight and litMaterial): lit
      // materials whose render state litMaterial can't draw, and everything in a region whose file
      // can't be read.
      // The walker's own: at other hours they dim as the main light does against noon's (setHour).
      this.hemi = new T.HemisphereLight(0xffffff, 0x7a6a55, 1.6); this.scene.add(this.hemi);
      const sun = this.sun = new T.DirectionalLight(0xfff4e0, 1.3); sun.position.set(-0.5, 1, -0.56); this.scene.add(sun);
      // The hour shown (the settings' Time of day: 0 to 24, noon at first).
      this.hour = options.hour != null && isFinite(options.hour) ? +options.hour : 12;
      // The game's space is left-handed (x, height, y): mirrored into three.js's right-handed one.
      this.world = new T.Group();
      this.world.scale.set(1, 1, -1);
      this.scene.add(this.world);
      // The stand-ins clicks are tested against (pickable): the same mirror, never drawn.
      this.pickRoot = new T.Group();
      this.pickRoot.scale.set(1, 1, -1);
      this.pickRoot.updateMatrixWorld(true);
      // The props apart, so the Props switch hides them (and their stand-ins stop taking clicks).
      this.propRoot = new T.Group();
      this.world.add(this.propRoot);
      this.pickProps = new T.Group();
      this.pickProps.scale.set(1, 1, -1);
      this.pickProps.updateMatrixWorld(true);
      // What's drawn besides the ground: the top bar's switches (showBar), kept in the browser.
      this.show = showSettings();
      this.propRoot.visible = this.show.props;
      this.pickMat = new T.MeshBasicMaterial({ side: T.DoubleSide });
      this.textures = new Map();
      // The name of the NPC or monster under the pointer, and the card a click on one opens.
      this.tag = el('div', { class: 'mwr-tag' });
      this.tag.style.display = 'none';
      this.card = el('div', { class: 'mwr-card' });
      this.card.style.display = 'none';
      box.append(this.tag, this.card);
      this.showBar();
      this.keys = new Set();
      this.yaw = 0; this.pitch = -0.25; this.speed = 1600;
      this.disposed = false;
      this.bindInput();
      this.resizeObs = new ResizeObserver(() => this.resize());
      this.resizeObs.observe(box);
      this.resize();
      // At the reader's frame rate (viewer3d.js frameRate: 60 a second unless they chose otherwise).
      this.frames = V().frameRate.loop((dt) => {
        if (this.disposed) return;
        this.step(dt);
        this.tickMap();
        this.tickProps(dt);
        this.tickCreatures(dt);
        if (this.sky) this.sky.mesh.position.copy(this.camera.position);
        this.renderer.render(this.scene, this.camera);
      });
    }

    // The time of day (h: hours, 0 to 24): the main light, the Global color and the sky as the
    // region's timetables have them then (regionAtmosphere). A region with its own sky time (indoors,
    // fixed skies, useskytime) keeps it. Changing it recompiles nothing: shared uniforms.
    setHour(h) {
      this.hour = ((+h % 24) + 24) % 24;
      const atm = this.atm;
      if (!atm || !this.light) return;
      const l = atm.at(this.hour / 24);
      this.lightInfo = l;
      this.light.ambient.value.set(...l.ambient);
      this.light.diffuse.value.set(...l.diffuse);
      this.light.toward.value.set(...l.toward).normalize();
      V().core.setWalkerLight(l.global, l.toward);
      if (this.sky) {
        this.sky.mat.uniforms.u.value = l.t + 0.5 / this.sky.w;
        this.sky.mat.uniforms.tint.value.set(...l.sky);
      }
      // The scene's own lights (the few parts not lit as the client lights them): the main light's
      // brightness on level ground against noon's.
      const level = (x) => x.ambient.reduce((s, c, i) => s + (c + x.diffuse[i] * Math.max(0, x.toward[1])) * [0.3, 0.59, 0.11][i], 0);
      const k = Math.max(0.05, level(l) / (level(atm.at(0.5)) || 1));
      this.hemi.intensity = 1.6 * k;
      this.sun.intensity = 1.3 * k;
    }

    // The toolbar's Show switches: NPCs, monsters, field bosses and props, each a chip that's lit while
    // on. Off, that kind isn't loaded or drawn at all (a slow computer can walk the bare ground); on
    // again, it loads then. Then Map (mapPanel), when the region has a minimap. On a narrow window the
    // chips keep only their icons (the CSS), named on hover.
    showBar() {
      const top = this.box.querySelector('.mwr-top'), group = top && top.querySelector('.mwr-layers');
      if (!group) return;
      const chip = (icon, label, title, on, onclick) => el('button', { type: 'button', class: 'mwr-chip', title, 'aria-pressed': String(on), html: icon + `<span class="t">${label}</span>`, onclick });
      for (const [key, label, title] of [['npc', 'NPCs', 'NPCs'], ['mob', 'Monsters', 'Monsters'], ['boss', 'Bosses', 'Field bosses'], ['props', 'Props', 'Props: buildings, trees, everything placed']]) {
        const b = chip(ICON[key], label, 'Show ' + title, this.show[key], () => { this.setShow(key, !this.show[key]); b.setAttribute('aria-pressed', String(this.show[key])); });
        group.append(b);
      }
      if (this.opts.minimap) {
        this.mapBtn = chip(ICON.map, 'Map', 'Show the map (M)', true, () => this.toggleMap(this.mapHidden));
        top.querySelector('.mwr-sep').before(this.mapBtn);
        this.mapBtn.before(el('span', { class: 'mwr-sep' }));
      }
    }

    setShow(key, on) {
      this.show[key] = on;
      saveShow(this.show);
      if (key === 'props') {
        this.propRoot.visible = on;
        if (on && this.groundDone && !this.propsLoading) { this.ui.ready(); this.loadProps().catch((e) => root.console && console.warn('[MabiWikiRegion] props', e)); }
        else if (on) this.ui.ready();
        else this.nothingShown();
      }
      this.crowdT = 1;
    }

    // The region's minimap (options.minimap: { src, aspect (height / width), toMap(x, y) -> percent from
    // its left and top, fromMap(px, py) -> x, y }, from the page) in a panel: moved by its title bar,
    // resized from any edge or corner (the picture keeps its shape), hidden with its x, the top bar's
    // Map or M. A click on the map takes the camera there, standing, still facing the same way; an
    // arrow shows where the camera is and which way it looks. Its place, size and whether it's open are
    // kept in the browser (MAP_KEY).
    mapPanel() {
      const mm = this.opts.minimap;
      if (!mm || !mm.src || this.mapEl) return;
      const panel = this.mapEl = el('div', { class: 'mwr-map', role: 'group', 'aria-label': 'Map' });
      const head = el('div', { class: 'mwr-map-h' }, el('span', { text: 'Map: click a spot to go there' }),
        el('button', { type: 'button', class: 'x', html: ICON.close, title: 'Hide the map (M)', 'aria-label': 'Hide the map', onclick: () => this.toggleMap(false) }));
      // The page's detailed map (mm.draw: its markers and spots, each named on hover), else the picture.
      const pic = this.mapPic = el('div', { class: 'mwr-map-pic' });
      this.mapMe = el('div', { class: 'mwr-map-me' });
      if (mm.draw) mm.draw(pic); else pic.append(el('img', { src: mm.src, alt: '', draggable: 'false' }));
      pic.append(this.mapMe);
      panel.append(head, pic);
      for (const e of ['n', 'e', 's', 'w', 'ne', 'nw', 'se', 'sw']) panel.append(el('div', { class: 'mwr-map-r ' + e }));
      this.box.append(panel);
      const saved = mapSettings();
      this.mapGeo = saved.geo || null;
      this.placeMap();
      this.toggleMap(saved.open !== false, true);
      // Moving (the title bar) and resizing (the edges): the pointer is captured until let go.
      const drag = (target, onMove) => target.addEventListener('pointerdown', (e) => {
        if (e.button !== 0 || e.target.closest('button')) return;
        e.preventDefault(); e.stopPropagation();
        target.setPointerCapture(e.pointerId);
        const g0 = Object.assign({}, this.mapGeo), x0 = e.clientX, y0 = e.clientY;
        const move = (ev) => { this.mapGeo.ax = null; onMove(g0, ev.clientX - x0, ev.clientY - y0); this.placeMap(); };
        const up = () => { target.removeEventListener('pointermove', move); target.removeEventListener('pointerup', up); this.anchorMap(); saveMap(this.mapGeo, !this.mapHidden); };
        target.addEventListener('pointermove', move); target.addEventListener('pointerup', up);
      });
      drag(head, (g0, dx, dy) => { this.mapGeo.left = g0.left + dx; this.mapGeo.top = g0.top + dy; });
      const a = mm.aspect || 1;
      for (const h of panel.querySelectorAll('.mwr-map-r')) {
        const e = h.classList[1];
        drag(h, (g0, dx, dy) => {
          // The new width from the side dragged (a corner: whichever side moved more), the height following.
          const byX = e.includes('e') ? g0.w + dx : e.includes('w') ? g0.w - dx : null;
          const byY = e.includes('s') ? g0.w + dy / a : e.includes('n') ? g0.w - dy / a : null;
          let w = byX == null ? byY : byY == null ? byX : (Math.abs(byX - g0.w) > Math.abs(byY - g0.w) ? byX : byY);
          w = Math.max(MAP_MIN, Math.min(w, this.box.clientWidth - 40, (this.box.clientHeight - 60) / a));
          this.mapGeo.w = w;
          if (e.includes('w')) this.mapGeo.left = g0.left + (g0.w - w);
          if (e.includes('n')) this.mapGeo.top = g0.top + (g0.w - w) * a;
        });
      }
      // A click (not a drag) on the map: there.
      let down = null;
      pic.addEventListener('pointerdown', (e) => { if (e.button === 0) { down = [e.clientX, e.clientY]; e.stopPropagation(); } });
      pic.addEventListener('pointerup', (e) => {
        if (!down || Math.hypot(e.clientX - down[0], e.clientY - down[1]) > 5) { down = null; return; }
        down = null;
        const r = pic.getBoundingClientRect(), p = mm.fromMap((e.clientX - r.left) / r.width * 100, (e.clientY - r.top) / r.height * 100);
        if (p) this.teleport(p.x, p.y);
      });
    }

    // The panel at mapGeo: { w: the picture's width, ax 'left' | 'right', dx, ay 'top' | 'bottom', dy:
    // the corner it's held to and how far from it } (first time: the bottom right), kept inside the
    // view; held to its nearest corner, it stays there when the window changes size. While being
    // moved or resized it goes by left and top (ax null) until let go (anchorMap).
    placeMap() {
      const mm = this.opts.minimap, panel = this.mapEl;
      if (!panel) return;
      const a = mm.aspect || 1, W = this.box.clientWidth, H = this.box.clientHeight;
      const g = this.mapGeo || (this.mapGeo = { w: Math.min(MAP_START, W * 0.3) });
      if (g.ax === undefined && g.left == null) Object.assign(g, { ax: 'right', dx: 14, ay: 'bottom', dy: 52 });
      g.w = Math.max(MAP_MIN, Math.min(g.w, W - 40, (H - 60) / a));
      const pw = g.w + 12, ph = g.w * a + MAP_HEAD + 6;
      if (g.ax) { g.left = g.ax === 'right' ? W - pw - g.dx : g.dx; g.top = g.ay === 'bottom' ? H - ph - g.dy : g.dy; }
      g.left = Math.max(0, Math.min(g.left, W - pw)); g.top = Math.max(0, Math.min(g.top, H - ph));
      Object.assign(panel.style, { left: g.left + 'px', top: g.top + 'px', width: pw + 'px', height: ph + 'px' });
    }

    // Holds the panel to the corner nearest it, where it was let go.
    anchorMap() {
      const g = this.mapGeo, r = this.mapEl.getBoundingClientRect(), W = this.box.clientWidth, H = this.box.clientHeight;
      g.ax = g.left + r.width / 2 > W / 2 ? 'right' : 'left'; g.dx = g.ax === 'right' ? W - g.left - r.width : g.left;
      g.ay = g.top + r.height / 2 > H / 2 ? 'bottom' : 'top'; g.dy = g.ay === 'bottom' ? H - g.top - r.height : g.top;
    }

    toggleMap(open, quiet) {
      if (!this.mapEl) return;
      this.mapHidden = !open;
      this.mapEl.style.display = open ? '' : 'none';
      if (this.mapBtn) this.mapBtn.setAttribute('aria-pressed', String(!!open));
      if (open) this.placeMap();
      if (!quiet) saveMap(this.mapGeo, !!open);
    }

    // The camera's arrow on the map: where it stands and the way it looks (yaw 0 looks north, up the map).
    tickMap() {
      if (!this.mapEl || this.mapHidden) return;
      const c = this.camera.position, p = this.opts.minimap.toMap(c.x, -c.z), me = this.mapMe;
      const inside = p && p.x >= 0 && p.x <= 100 && p.y >= 0 && p.y <= 100;
      me.style.display = inside ? '' : 'none';
      if (inside) { me.style.left = p.x + '%'; me.style.top = p.y + '%'; me.style.transform = 'rotate(' + (-this.yaw) + 'rad)'; }
    }

    // Straight to (x, y), standing on what's there, still facing the same way.
    teleport(x, y) {
      this.flight = null;
      this.moved = true;
      this.setCamera(x, y, this.floorAt(x, y) + EYE, this.yaw, this.pitch);
      this.crowdT = 1;
    }

    // The surfaces clicks and the camera's footing test: the ground, and the props while shown.
    pickTargets() {
      return this.show.props ? this.pickRoot.children.concat(this.pickProps.children) : this.pickRoot.children;
    }

    resize() {
      const w = this.box.clientWidth || 1, h = this.box.clientHeight || 1;
      this.renderer.setSize(w, h, false);
      this.camera.aspect = w / h;
      this.camera.updateProjectionMatrix();
      this.placeMap();
    }

    // Like Street View: drag to look around, click a spot to fly there (a ring under the pointer shows
    // where); L captures the mouse for free looking (Esc lets it go); the keys fly anywhere.
    bindInput() {
      const T = this.T, c = this.renderer.domElement;
      c.tabIndex = 0;
      this.ray = new T.Raycaster();
      this.ring = new T.Mesh(new T.RingGeometry(55, 80, 40), new T.MeshBasicMaterial({ color: 0xff2a2a, transparent: true, opacity: 0.85, depthTest: false, side: T.DoubleSide }));
      this.ring.rotation.x = -Math.PI / 2;
      this.ring.renderOrder = 10;
      this.ring.visible = false;
      this.scene.add(this.ring);
      this.onLock = () => this.box.classList.toggle('locked', document.pointerLockElement === c);
      document.addEventListener('pointerlockchange', this.onLock);
      this.onMove = (e) => {
        if (document.pointerLockElement !== c) return;
        this.yaw -= e.movementX * 0.0025;
        this.pitch = Math.max(-1.55, Math.min(1.55, this.pitch - e.movementY * 0.0025));
      };
      document.addEventListener('mousemove', this.onMove);
      // Dragging looks around; a press that hardly moves is a click: fly to where it points.
      let drag = null, moved = 0;
      c.addEventListener('pointerdown', (e) => { if (!document.pointerLockElement && e.button === 0) { drag = [e.clientX, e.clientY]; moved = 0; c.setPointerCapture(e.pointerId); } });
      // A click on an NPC or a monster opens its card (creatureCard) instead.
      c.addEventListener('pointerup', (e) => {
        if (drag && moved < 5 && !document.pointerLockElement) {
          const who = this.creatureAt(e);
          if (who) this.creatureCard(who, e);
          else { this.creatureCard(null); const hit = this.pick(e); if (hit) this.flyTo(hit); }
        }
        drag = null;
      });
      this.onUp = () => { drag = null; };
      document.addEventListener('pointerup', this.onUp);
      c.addEventListener('pointermove', (e) => {
        if (document.pointerLockElement) return;
        if (drag) {
          moved += Math.abs(e.clientX - drag[0]) + Math.abs(e.clientY - drag[1]);
          this.moved = true;
          this.yaw -= (e.clientX - drag[0]) * 0.004; this.pitch = Math.max(-1.55, Math.min(1.55, this.pitch - (e.clientY - drag[1]) * 0.004));
          drag = [e.clientX, e.clientY];
          this.ring.visible = false;
          return;
        }
        this.hover = e;
      });
      c.addEventListener('pointerleave', () => { this.hover = null; this.ring.visible = false; });
      this.onKeyDown = (e) => {
        if (e.target && /input|select|textarea/i.test(e.target.tagName)) return;
        const k = e.code;
        if (k === 'KeyM' && this.mapEl) { this.toggleMap(this.mapHidden); e.preventDefault(); return; }
        if (k === 'KeyL' && c.requestPointerLock) { if (document.pointerLockElement) document.exitPointerLock(); else c.requestPointerLock(); e.preventDefault(); return; }
        if (/^(Key[WASDQE]|Space|ShiftLeft|ShiftRight|ControlLeft|ControlRight|Arrow\w+)$/.test(k)) { this.keys.add(k); e.preventDefault(); }
      };
      this.onKeyUp = (e) => this.keys.delete(e.code);
      this.onBlur = () => this.keys.clear();
      document.addEventListener('keydown', this.onKeyDown);
      document.addEventListener('keyup', this.onKeyUp);
      root.addEventListener('blur', this.onBlur);
      c.addEventListener('wheel', (e) => { e.preventDefault(); this.speed = Math.max(100, Math.min(20000, this.speed * (e.deltaY < 0 ? 1.2 : 1 / 1.2))); }, { passive: false });
    }

    // What the pointer is over: the nearest ground or prop surface, as a three.js point, or null.
    pick(e) {
      const rect = this.renderer.domElement.getBoundingClientRect();
      const ndc = new this.T.Vector2(((e.clientX - rect.left) / rect.width) * 2 - 1, -((e.clientY - rect.top) / rect.height) * 2 + 1);
      this.ray.setFromCamera(ndc, this.camera);
      const hits = this.ray.intersectObjects(this.pickTargets(), false);
      return hits.length ? hits[0].point : null;
    }

    // Flies to a clicked point: there, at standing eye height, still looking the same way.
    flyTo(p) {
      const from = this.camera.position.clone();
      const to = new this.T.Vector3(p.x, p.y + EYE, p.z);
      const dist = from.distanceTo(to);
      this.flight = { from, to, t: 0, dur: Math.min(1.6, 0.35 + dist / 6000) };
      this.moved = true;
      // Looking down steeply from the sky, level out a little on the way.
      this.flight.pitch0 = this.pitch;
      this.flight.pitch1 = Math.max(-0.35, Math.min(0.2, this.pitch));
    }

    // Free flight: forward follows where the camera looks (pitch included).
    step(dt) {
      const k = this.keys, T = this.T;
      if (this.flight) {
        const f = this.flight;
        f.t = Math.min(1, f.t + dt / f.dur);
        const e = f.t < 0.5 ? 2 * f.t * f.t : 1 - Math.pow(-2 * f.t + 2, 2) / 2;  // ease in and out
        this.camera.position.lerpVectors(f.from, f.to, e);
        // An arc: up a little in the middle of a long hop.
        this.camera.position.y += Math.sin(Math.PI * f.t) * Math.min(1500, f.from.distanceTo(f.to) * 0.15);
        this.pitch = f.pitch0 + (f.pitch1 - f.pitch0) * e;
        if (f.t >= 1) this.flight = null;
      }
      // The ring under the pointer, or the name of the NPC or monster there (a few times a second is
      // enough for the raycast).
      if (this.hover && !this.flight && (this.hoverTick = (this.hoverTick || 0) + 1) % 3 === 0) {
        const who = this.creatureAt(this.hover), p = who ? null : this.pick(this.hover);
        this.ring.visible = !!p;
        if (p) {
          this.ring.position.set(p.x, p.y + 6, p.z);
          const s = Math.max(0.6, Math.min(8, this.camera.position.distanceTo(p) / 2500));
          this.ring.scale.set(s, s, s);
        }
        const name = who ? this.creatureName(who) : '';
        if (name !== this.tagText) { this.tag.textContent = this.tagText = name; this.tag.style.display = name ? '' : 'none'; }
        if (name) { const r = this.box.getBoundingClientRect(); this.tag.style.left = (this.hover.clientX - r.left + 14) + 'px'; this.tag.style.top = (this.hover.clientY - r.top + 10) + 'px'; }
      } else if (!this.hover && this.tagText) { this.tag.style.display = 'none'; this.tagText = ''; }
      const fwd = (k.has('KeyW') || k.has('ArrowUp') ? 1 : 0) - (k.has('KeyS') || k.has('ArrowDown') ? 1 : 0);
      const side = (k.has('KeyD') || k.has('ArrowRight') ? 1 : 0) - (k.has('KeyA') || k.has('ArrowLeft') ? 1 : 0);
      const up = (k.has('Space') || k.has('KeyE') ? 1 : 0) - (k.has('ControlLeft') || k.has('ControlRight') || k.has('KeyQ') ? 1 : 0);
      const cam = this.camera;
      cam.rotation.set(this.pitch, this.yaw, 0, 'YXZ');
      if (fwd || side || up) {
        this.flight = null;
        this.moved = true;
        const v = this.speed * (k.has('ShiftLeft') || k.has('ShiftRight') ? 4 : 1) * dt;
        const dir = new T.Vector3(); cam.getWorldDirection(dir);
        const right = new T.Vector3().crossVectors(dir, new T.Vector3(0, 1, 0)).normalize();
        cam.position.addScaledVector(dir, fwd * v).addScaledVector(right, side * v);
        cam.position.y += up * v;
      }
      if (this.ui.pos && this.areas) {
        const gx = cam.position.x, gy = -cam.position.z;
        const a = this.areas.find((q) => gx >= q.x0 && gx < q.x0 + q.px * PLANE && gy >= q.y0 && gy < q.y0 + q.py * PLANE);
        const t = `${Math.round(gx)}, ${Math.round(gy)}  \u00B7  height ${Math.round(cam.position.y)}${a ? '  \u00B7  ' + a.name : ''}  \u00B7  speed ${Math.round(this.speed)}`;
        if (t !== this.lastPos) { this.ui.pos(t); this.lastPos = t; }
      }
    }

    // Puts the camera at a game position (x, y on the ground; h height) looking along yaw/pitch (radians).
    setCamera(x, y, h, yaw, pitch) {
      this.camera.position.set(x, h, -y);
      if (yaw != null) this.yaw = yaw;
      if (pitch != null) this.pitch = pitch;
      this.step(0);
    }

    // A ground texture (material/terrain/<name>/<name>.dds): repeated, no mipmaps... the game's
    // terrain samples with mipmaps, so these get them (it keeps the far ground from shimmering).
    groundTexture(name) {
      if (!this.textures.has('g:' + name)) {
        this.textures.set('g:' + name, (async () => {
          const path = 'material/terrain/' + name + '/' + name + '.dds';
          const img = V().core.decodeDds(await this.packs.read(path));
          if (!img) return null;
          const T = this.T, t = new T.DataTexture(img.px, img.w, img.h);
          t.wrapS = t.wrapT = T.ClampToEdgeWrapping;
          t.magFilter = T.LinearFilter; t.minFilter = T.LinearMipmapLinearFilter; t.generateMipmaps = true;
          t.anisotropy = Math.min(8, this.renderer.capabilities.getMaxAnisotropy());
          t.flipY = false;
          t.needsUpdate = true;
          return dropPixels(t);
        })());
      }
      return this.textures.get('g:' + name);
    }

    // A ground texture's material. Its own material's render state (material/_define/material/
    // terrain: rs_terrain or rs_terrain_gloss, both receiving the main light) lit by the region's main
    // light, as the client draws the ground (viewer3d.js litMaterial): the points' colors (0x80 most
    // places) are the D3D diffuse as they are (the client leaves the ground's colors unscaled,
    // CPlane's vertex fill; an alpha of 1 is made 255, as MeshBuf does). Without a material or a main
    // light: the scene's lights, the colors doubled (twiceColor, 0x80 neutral).
    groundMaterial(map, rs) {
      const T = this.T;
      if (map && rs && rs.mainLight && this.light && V().core.litStages(rs)) return V().core.litMaterial(T, rs, map, this.light);
      return twiceColor(new T.MeshLambertMaterial({ map, vertexColors: true, side: T.DoubleSide, color: map ? 0xffffff : 0x6b8f4e }));
    }

    propTexture(name, img) {
      if (!img) return null;
      if (!this.textures.has('p:' + name)) {
        const T = this.T, t = new T.DataTexture(img.px, img.w, img.h);
        t.wrapS = t.wrapT = T.RepeatWrapping;
        t.magFilter = T.LinearFilter; t.minFilter = T.LinearMipmapLinearFilter; t.generateMipmaps = true;
        t.flipY = false;
        t.needsUpdate = true;
        this.textures.set('p:' + name, dropPixels(t));
      }
      return this.textures.get('p:' + name);
    }

    async load() {
      const T = this.T, packs = this.packs;
      const folder = await regionFolder(packs, this.region);
      const names = folder ? areaFiles(packs, folder) : [];
      if (!names.length) { this.ui.fail('This region isn\'t in your game\'s files.'); return; }
      const tiles = readTileIndex(await packs.read('db/tileindex.data'));
      this.areas = [];
      for (const n of names) {
        let d = null;
        try { d = await packs.read(n); } catch (e) { d = null; }
        if (this.disposed) return;
        try { this.areas.push(readArea(d)); } catch (e) { if (root.console) console.warn('[MabiWikiRegion]', n, e); }
        this.ui.progress(this.areas.length / names.length * 0.15, 'Reading the region...');
      }
      if (!this.areas.length) { this.ui.fail('This region\'s ground couldn\'t be read.'); return; }
      this.tiles = tiles;
      // Everything is loaded at once, so the far plane covers the whole region from any corner.
      const span = (k, n) => [Math.min(...this.areas.map((a) => a[k])), Math.max(...this.areas.map((a) => a[k] + a[n] * PLANE))];
      const [x0, x1] = span('x0', 'px'), [y0, y1] = span('y0', 'py');
      this.camera.far = Math.max(60000, Math.hypot(x1 - x0, y1 - y0) * 1.5 + 20000);
      this.camera.updateProjectionMatrix();
      this.ray.far = this.camera.far;
      // Start where players arrive (startSpot), or at the given spot, standing, facing the most props.
      const id = this.regionId = await regionIdOf(packs, folder);
      let start;
      if (this.opts.x != null && this.opts.y != null) start = { x: +this.opts.x, y: +this.opts.y, h: this.groundAt(+this.opts.x, +this.opts.y), why: 'given' };
      else {
        const info = await arrivalInfo(packs);
        if (this.disposed) return;
        start = this.startSpot(info, id, folder);
      }
      const sx = start.x, sy = start.y;
      this.start = start;
      this.setCamera(sx, sy, start.h + EYE, this.facing(sx, sy, (x0 + x1) / 2, (y0 + y1) / 2), -0.12);
      // The ground: a mesh per area and texture (a material per texture). Kept on the CPU only
      // what clicking needs (pickable: positions and triangles); the rest goes once uploaded.
      // terrain_white / terrain_black / terrain_whiteback: plain filler under ground nobody walks
      // (behind the border hills, beyond the region's edge, under a room's floor); left out like
      // the space past it.
      const skip = (t) => FILLER.test(tiles.get(t) || '');
      const mats = new Map();
      // The region's main light at the hour shown (regionAtmosphere), shared by every lit material, with
      // the Global color and the sky dome; the material table, for each ground texture's render state.
      const atm = this.atm = await regionAtmosphere(packs, folder).catch(() => null);
      if (this.disposed) return;
      const light = atm ? atm.at(this.hour / 24) : null;
      this.lightInfo = light;
      this.light = light ? V().core.litUniforms(T, light) : null;
      if (atm && atm.sky) {
        const img = readGradation(await packs.read(atm.sky).catch(() => null));
        if (this.disposed) return;
        if (img) {
          this.sky = skyDome(T, img, this.camera.far * 0.9);
          this.scene.add(this.sky.mesh);
        }
      }
      if (light) this.setHour(this.hour);
      // Whether the time of day changes anything here (the settings grey it out otherwise).
      if (this.ui.atmosphere) this.ui.atmosphere({ timed: !!(atm && atm.own == null), indoor: !!(atm && atm.indoor) });
      const table = await V().core.materials(packs);
      let i = 0, drawn = 0;
      for (const a of this.areas) {
        if (this.disposed) return;
        for (const [tile, m] of buildGround(a, skip)) {
          const name = tiles.get(tile);
          if (!mats.has(tile)) {
            const map = name ? await this.groundTexture(name) : null;
            if (this.disposed) return;
            mats.set(tile, this.groundMaterial(map, name ? V().core.renderState(table, name) : null));
          }
          const g = new T.BufferGeometry();
          g.setAttribute('position', new T.BufferAttribute(m.pos, 3));
          g.setAttribute('normal', dropAfterUpload(new T.BufferAttribute(m.nrm, 4, true)));
          g.setAttribute('uv', dropAfterUpload(new T.BufferAttribute(m.uv, 2, true)));
          // The point colors: the D3D diffuse, 0x80 most places (groundMaterial).
          g.setAttribute('color', dropAfterUpload(new T.BufferAttribute(m.col, 4, true)));
          g.setIndex(new T.BufferAttribute(m.verts > 65535 ? m.idx : Uint16Array.from(m.idx), 1));
          g.computeBoundingSphere();
          const o = new T.Mesh(g, mats.get(tile));
          o.matrixAutoUpdate = false;
          this.world.add(o);
          this.pickable(o);
          drawn++;
        }
        // The planes' tiling and colors are drawn now; their heights stay (groundAt).
        for (const col of a.planes) for (const p of col) { p.nx = p.nz = p.col = p.a = p.b = p.cellTex = null; }
        this.ui.progress(0.15 + (++i / this.areas.length) * 0.25, 'Building the ground...');
      }
      this.ui.ready();
      this.drawn = drawn; this.groundDone = true;
      this.mapPanel();
      let top = -Infinity;
      for (const a of this.areas) { top = Math.max(top, a.hi); for (const p of a.propList) top = Math.max(top, p.pos[2], p.box[4]); }
      this.top = Number.isFinite(top) ? top + 1000 : 20000;
      // Props (unless switched off: then when they're switched on), then the NPCs and monsters, who
      // stand on the props (a room's floor).
      if (this.show.props) await this.loadProps();
      else { this.settle(); this.nothingShown(); }
      if (!this.disposed) this.startCreatures();
    }

    // The props, nearest the start first, a class at a time: one instanced mesh per part, in
    // propRoot (hidden with the Props switch; their click stand-ins in pickProps).
    async loadProps() {
      if (this.propsLoading || this.disposed) return;
      this.propsLoading = true;
      const packs = this.packs, sx = this.start.x, sy = this.start.y;
      const classes = await propClasses(packs);
      const out = { textures: {}, texinfo: {}, bases: V().core.byBase(packs), mats: await V().core.materials(packs) };
      if (this.disposed) return;
      const groups = new Map();
      for (const a of this.areas) for (const p of a.propList) {
        const cls = classes.get(p.cls);
        if (!cls || (cls.event && !this.opts.events)) continue;
        const key = cls.name + ':' + (p.state || 'single').toLowerCase();
        if (!groups.has(key)) groups.set(key, { cls, state: p.state, list: [], near: Infinity });
        const gr = groups.get(key);
        gr.list.push(p);
        gr.near = Math.min(gr.near, Math.hypot(p.pos[0] - sx, p.pos[1] - sy));
      }
      const order = [...groups.values()].sort((a, b) => a.near - b.near);
      let n = 0, shown = 0;
      let settled = false;
      for (const gr of order) {
        if (this.disposed) return;
        // The props within 3000 of the start are in: stand and look (settle).
        if (!settled && gr.near > 3000) { this.settle(); settled = true; }
        let model = null;
        try { model = await propModel(packs, gr.cls, out, gr.state); } catch (e) { if (root.console) console.warn('[MabiWikiRegion]', gr.cls.name, e); }
        if (this.disposed) return;
        if (model) { this.addProps(model, gr.list, out); shown += gr.list.length; }
        // The model lives on in the scene (positions and triangles kept for clicking): the
        // converted copy isn't kept for another visit.
        packs.memo.delete('propmodel:' + gr.cls.name + ':' + (gr.state || 'single').toLowerCase());
        n++;
        if (this.ui.pos && n % 10 === 0) this.ui.pos(`Loading props: ${n} of ${order.length} kinds`);
      }
      // The decoded textures are on the GPU now: the shared cache lets go of them.
      for (const t of Object.keys(out.textures)) packs.memo.delete((t.startsWith('gloss:') ? '' : 'tex:') + t.toLowerCase());
      this.lastPos = '';
      this.stats = { areas: this.areas.length, kinds: order.length, props: shown };
      this.propsShown = shown;
      this.settle();
      // NPCs and monsters made before the props were in (Props was off) stand on them now.
      for (const c of this.crowd || []) if (c.made) c.made.object.position.y = this.floorAt(c.x, c.y);
      // Houses and halls whose scenery is set up while the game runs keep nothing in their files.
      if (!shown && !this.drawn) this.ui.fail('This region has no ground or scenery in your game\'s files to show (it is filled in while the game runs).');
    }

    // A room is all props: with them switched off and no ground drawn, say so (the switch stays usable).
    nothingShown() {
      if (!this.drawn && !this.show.props) this.ui.fail('This place is made of props: switch on Props (top right) to see it.');
    }

    // Approximate ground height at a game position (the nearest plane point), for the start.
    // shown: only ground that is drawn (not filler, not a hole), else null.
    groundAt(x, y, shown) {
      for (const a of this.areas || []) {
        const px = Math.floor((x - a.x0) / PLANE), py = Math.floor((y - a.y0) / PLANE);
        if (px < 0 || py < 0 || px >= a.px || py >= a.py) continue;
        const p = a.planes[px][py], i = Math.min(4, Math.round((x - a.x0 - px * PLANE) / CELL)), j = Math.min(4, Math.round((y - a.y0 - py * PLANE) / CELL));
        if (shown && !this.planeShown(p)) return null;
        return p.h[i * 5 + j];
      }
      return shown ? null : 0;
    }

    // A plane draws something: a terrain block stands on it, or one of its textures isn't filler.
    planeShown(p) {
      return !!p.block || p.tex.some((t) => t && !FILLER.test((this.tiles && this.tiles.get(t)) || ''));
    }

    // Where the walk starts: the region's arrival (arrivalInfo), best first:
    //   1. an event a portal lands on (db/portal.xml: a town's square, a dungeon lobby's entrance);
    //   2. the event most doors from other regions lead to (db/regionlinkinfo.xml exitid);
    //   3. a named spot (type 13 or 1) called a spawn, a square, a start or an arrival, then any;
    //   ties go to the spot with the most props around it (the built-up part, not a corner field);
    //   4. a door's landing position with no event behind it;
    //   5. the busiest 2000 x 2000 square of props;
    //   6. the drawn ground nearest the middle of the largest area.
    // { x, y, h (the ground or floor there), why }.
    startSpot(info, regionId, folder) {
      const props = [];
      for (const a of this.areas) for (const p of a.propList) props.push(p.pos);
      const around = (x, y) => { let n = 0; for (const q of props) if (Math.abs(q[0] - x) < 3000 && Math.abs(q[1] - y) < 3000) n++; return n; };
      const links = (regionId != null && info.links.get(regionId)) || [];
      const linkCount = new Map();
      for (const l of links) if (l.id) linkCount.set(l.id, (linkCount.get(l.id) || 0) + 1);
      const f = String(folder).toLowerCase();
      let best = null;
      for (const a of this.areas) {
        for (const e of a.eventList) {
          const named = e.type === 13 || e.type === 1, zone = info.zones.has(f + '/' + a.name.toLowerCase() + '/' + e.name.toLowerCase()), n = linkCount.get(e.id) || 0;
          if (!named && !zone && !n) continue;
          const score = (zone ? 1000 : 0) + Math.min(n, 10) * 20 + (/spawn|square|start|arriv/i.test(e.name) ? 5 : /^_?from|inportal/i.test(e.name) ? 2 : 0) + (named ? 1 : 0);
          if (best && score < best.score) continue;
          const busy = around(e.pos[0], e.pos[1]);
          if (best && score === best.score && busy <= best.busy) continue;
          best = { score, busy, x: e.pos[0], y: e.pos[1], h: e.pos[2], why: 'event ' + a.name + '/' + e.name };
        }
      }
      if (best) {
        // The event's height is where players stand; a floor drawn above it (rare) wins.
        const g = this.groundAt(best.x, best.y, true);
        if (g != null && g > best.h) best.h = g;
        return best;
      }
      const inside = (x, y) => this.areas.some((a) => x >= a.x0 && x < a.x0 + a.px * PLANE && y >= a.y0 && y < a.y0 + a.py * PLANE);
      const door = links.find((l) => inside(l.x, l.y));
      if (door) return { x: door.x, y: door.y, h: this.groundAt(door.x, door.y), why: 'door' };
      if (props.length) {
        const cells = new Map();
        for (const q of props) {
          const k = Math.floor(q[0] / 2000) + ',' + Math.floor(q[1] / 2000);
          const c = cells.get(k) || { n: 0, x: 0, y: 0, h: 0 };
          c.n++; c.x += q[0]; c.y += q[1]; c.h += q[2];
          cells.set(k, c);
        }
        const c = [...cells.values()].sort((a, b) => b.n - a.n)[0], x = c.x / c.n, y = c.y / c.n;
        const g = this.groundAt(x, y, true);
        return { x, y, h: g != null ? g : c.h / c.n, why: 'props' };
      }
      const big = this.areas.slice().sort((a, b) => b.px * b.py - a.px * a.py)[0];
      const mx = big.x0 + big.px * PLANE / 2, my = big.y0 + big.py * PLANE / 2;
      let spot = null;
      for (const a of this.areas) {
        for (let x = 0; x < a.px; x++) for (let y = 0; y < a.py; y++) {
          if (!this.planeShown(a.planes[x][y])) continue;
          const cx = a.x0 + (x + 0.5) * PLANE, cy = a.y0 + (y + 0.5) * PLANE, d = Math.hypot(cx - mx, cy - my);
          if (!spot || d < spot.d) spot = { d, x: cx, y: cy };
        }
      }
      if (!spot) spot = { x: mx, y: my };
      return { x: spot.x, y: spot.y, h: this.groundAt(spot.x, spot.y), why: 'middle' };
    }

    // Once the props near the start are in (and again when all are), stand on what is really there
    // and look somewhere open, unless the walker has moved already:
    //   height: straight down from above the region, the upward face nearest the start's height (a
    //     room's floor over filler ground, a sky island over nothing, the ground; not a roof, a
    //     ceiling's top or an island's underside);
    //   facing: the 16 directions scored by the props that way (facing), each kept only as much as
    //     the view is open there (looking straight into a wall or a pillar counts for nothing); in a
    //     room (all the props within 6000), toward the middle of its props (by footprint, so the
    //     room's shell leads): a room's arrival is at
    //     its door, and its walls stand on two sides only (the game looks in from the open ones).
    settle() {
      if (this.moved || !this.start || this.disposed) return;
      const T = this.T, s = this.start, ray = new T.Raycaster();
      const objs = this.pickTargets();
      const m4 = new T.Matrix4(), mi = new T.Matrix4(), a = new T.Vector3(), b = new T.Vector3(), c = new T.Vector3();
      // A hit's face normal in the drawn space, from its winding there (the game's front faces turn
      // clockwise there: checked on floors and roofs, whose tops and undersides come in pairs);
      // props only: the ground's planes count from either side.
      const facesUp = (hit) => {
        const o = hit.object;
        if (!o.isInstancedMesh || !hit.face) return true;
        o.getMatrixAt(hit.instanceId, mi);
        m4.multiplyMatrices(o.matrixWorld, mi);
        const pa = o.geometry.attributes.position;
        a.fromBufferAttribute(pa, hit.face.a).applyMatrix4(m4); b.fromBufferAttribute(pa, hit.face.b).applyMatrix4(m4); c.fromBufferAttribute(pa, hit.face.c).applyMatrix4(m4);
        b.sub(a); c.sub(a); b.cross(c).normalize();
        return b.y < -0.3;
      };
      ray.set(new T.Vector3(s.x, this.top, -s.y), new T.Vector3(0, -1, 0));
      ray.far = Infinity;
      let h = null, flat = null;
      for (const hit of ray.intersectObjects(objs, false)) {
        const y = hit.point.y;
        if (flat == null || Math.abs(y - s.h) < Math.abs(flat - s.h)) flat = y;
        if (facesUp(hit) && (h == null || Math.abs(y - s.h) < Math.abs(h - s.h))) h = y;
      }
      if (h == null) h = flat;
      if (h == null) h = s.h;
      const eye = new T.Vector3(s.x, h + EYE, -s.y);
      const bins = this.bins(s.x, s.y), dir = new T.Vector3();
      let best = -1, bestScore = -1, open = -1, openYaw = this.yaw;
      ray.far = 8000;
      for (let i = 0; i < 16; i++) {
        const yaw = i * Math.PI / 8;
        dir.set(-Math.sin(yaw), 0, -Math.cos(yaw));
        ray.set(eye, dir);
        const hit = ray.intersectObjects(objs, false)[0];
        const d = hit ? hit.distance : 8000;
        if (d > open + 1) { open = d; openYaw = yaw; }
        // Nothing that way at all is a room's open side (the void past it): half as good as a view
        // across the room.
        const score = bins[i] * (!hit ? 0.5 : d < 300 ? 0 : d < 1000 ? 0.3 : 1);
        if (score > bestScore) { bestScore = score; best = yaw; }
      }
      let yaw = bestScore > 0 ? best : openYaw;
      let n = 0, mx = 0, my = 0, x0 = Infinity, y0 = Infinity, x1 = -Infinity, y1 = -Infinity;
      for (const a of this.areas) {
        for (const p of a.propList) {
          // Weighted by its footprint: the room's own shell (one big prop) leads.
          const b = p.box, w = Math.max(1, (b[3] - b[0]) * (b[5] - b[2]));
          n += w; mx += w * (b[0] + b[3]) / 2; my += w * (b[2] + b[5]) / 2;
          x0 = Math.min(x0, p.pos[0]); x1 = Math.max(x1, p.pos[0]); y0 = Math.min(y0, p.pos[1]); y1 = Math.max(y1, p.pos[1]);
        }
      }
      if (n && x1 - x0 < 6000 && y1 - y0 < 6000 && Math.hypot(mx / n - s.x, my / n - s.y) > 150) yaw = Math.atan2(-(mx / n - s.x), my / n - s.y);
      this.setCamera(s.x, s.y, h + EYE, yaw, this.pitch);
    }

    // The props around (x, y), 400 to 8000 away, by direction (16, yaw i * 22.5 degrees), each
    // counting its neighbours half.
    bins(x, y) {
      const raw = new Float64Array(16), out = new Float64Array(16);
      for (const a of this.areas) {
        for (const p of a.propList) {
          const dx = p.pos[0] - x, dy = p.pos[1] - y, d = Math.hypot(dx, dy);
          if (d < 400 || d > 8000) continue;
          raw[(Math.round(Math.atan2(-dx, dy) / (Math.PI / 8)) + 16) % 16]++;
        }
      }
      for (let i = 0; i < 16; i++) out[i] = raw[i] + 0.5 * (raw[(i + 1) % 16] + raw[(i + 15) % 16]);
      return out;
    }

    // The yaw that looks from (x, y) toward the most props 400 to 8000 away (16 directions, each
    // counting its neighbours half), else toward (cx, cy). Yaw 0 looks up the map (+y).
    facing(x, y, cx, cy) {
      const bins = this.bins(x, y);
      let bi = -1, bv = 0;
      for (let i = 0; i < 16; i++) if (bins[i] > bv) { bv = bins[i]; bi = i; }
      if (bi >= 0) return bi * Math.PI / 8;
      return Math.hypot(cx - x, cy - y) > 1 ? Math.atan2(-(cx - x), cy - y) : 0;
    }

    // A class's props in one state: an instanced mesh per part, each instance at its prop's placement.
    // With an animation (model.animation on model.bones; a part's vertices baked on bone boneIndex),
    // the parts take its pose: the time-zero pose now (some differ from the bind pose: Dunbarton's
    // gate blocks), and when it moves, a new pose every frame (tickProps). The game starts each
    // prop's looping animation when the region's props are made, all together, so one clock serves
    // the whole batch.
    addProps(model, list, out) {
      const T = this.T;
      const actors = list.map((p) => propMatrix(p));
      const mats = actors.map((a) => new T.Matrix4().set(...a));
      const drawn = [], bones = [];
      for (const m of model.meshes) {
        if (!m.tris) continue;
        const g = new T.BufferGeometry();
        g.setAttribute('position', new T.BufferAttribute(m.pos, 3));
        g.setAttribute('normal', dropAfterUpload(new T.BufferAttribute(m.nrm, 3)));
        g.setAttribute('uv', dropAfterUpload(new T.BufferAttribute(m.uv, 2)));
        g.setAttribute('color', dropAfterUpload(new T.BufferAttribute(m.col, 4, true)));
        g.setIndex(new T.BufferAttribute(m.idx, 1));
        const info = out.texinfo[m.texture], rs = info && info.rs;
        const map = this.propTexture(m.texture, out.textures[m.texture]);
        const gname = rs && rs.gloss ? 'gloss:' + rs.gloss : '';
        // Lit parts (terrain blocks) take the region's main light (litMaterial) and, like the unlit
        // ones, the prop's color (CRC_Mesh::ColorOverride, the instance color).
        const { mat, unlit, override } = V().core.propMaterial(T, rs, map, gname ? this.propTexture(gname, out.textures[gname]) : null, m.alpha, this.light);
        const o = new T.InstancedMesh(g, mat, mats.length);
        o.name = m.texture || '';
        mats.forEach((M, i) => o.setMatrixAt(i, M));
        if (unlit || override) {
          const ic = new Float32Array(list.length * 3);
          list.forEach((p, i) => ic.set(partColor(m.colormap, p.colors), i * 3));
          o.instanceColor = new T.InstancedBufferAttribute(ic, 3);
        }
        o.instanceMatrix.needsUpdate = true;
        drawn.push(o); bones.push(m.boneIndex != null ? m.boneIndex : -1);
      }
      const ani = model.animation, sk = model.bones;
      let moving = false;
      if (ani && sk && sk.length && bones.some((x) => x >= 0)) {
        const batch = { actors, meshes: drawn, bones, ani, sk, t: 0, moving: !V().core.staticAnimation(ani) };
        this.poseBatch(batch);
        if ((moving = batch.moving)) (this.movingProps || (this.movingProps = [])).push(batch);
      }
      for (const o of drawn) {
        o.computeBoundingSphere();
        // A moving part sweeps past where it stands now (a windmill's sails): room for that.
        if (moving) o.boundingSphere.radius *= 1.5;
        this.propRoot.add(o);
        this.pickable(o, true);
      }
    }

    // A batch's parts at its clock's time: each instance's placement x its part's bone's posed world x
    // inverse(bind world) (viewer3d.js boneDeltas); parts on no bone keep their placement.
    poseBatch(b) {
      const D = V().core.boneDeltas(b.sk, b.ani, b.t, true), M = this.poseM || (this.poseM = new this.T.Matrix4());
      b.meshes.forEach((o, k) => {
        const d = b.bones[k] >= 0 && D[b.bones[k]];
        if (!d) return;
        for (let i = 0; i < b.actors.length; i++) o.setMatrixAt(i, rowProduct(M, b.actors[i], d));
        o.instanceMatrix.needsUpdate = true;
      });
    }

    // Moving props, each frame while Props is on.
    tickProps(dt) {
      if (!this.movingProps || !this.show.props) return;
      for (const b of this.movingProps) { b.t += dt * 1000; this.poseBatch(b); }
    }

    // NPCs and monsters (creatureList), drawn by viewer3d.js's makeCreature. Only those near the
    // camera are made (a field has thousands): within CREATURE_NEAR, the nearest CREATURE_MAX, made a
    // few at a time, nearest first; others are hidden, and the farthest of those let go once more than
    // CREATURE_KEEP are kept. Each plays its idle animation. The top bar's NPCs and Monsters switches
    // (and Field bosses: show.npc, show.mob, show.boss) leave a kind out: none of it is made or drawn.
    startCreatures() {
      if (this.disposed || this.opts.creatures === false || !V().core.makeCreature) return;
      this.crowd = creatureList(this.regionId).map((c) => Object.assign(c, { made: null, busy: false, failed: false, d: Infinity }));
      if (!this.crowd.length) return;
      this.crowdT = 1; this.making = 0;
    }

    tickCreatures(dt) {
      const crowd = this.crowd;
      if (!crowd || !crowd.length) return;
      // A few times a second: who's near, which to show, which to make next.
      if ((this.crowdT += dt) > 0.25) {
        this.crowdT = 0;
        const gx = this.camera.position.x, gy = -this.camera.position.z;
        for (const c of crowd) c.d = Math.hypot(c.x - gx, c.y - gy);
        const near = crowd.filter((c) => this.show[c.kind] && c.d < CREATURE_NEAR && !c.failed).sort((a, b) => a.d - b.d).slice(0, CREATURE_MAX);
        const want = new Set(near);
        for (const c of crowd) if (c.made) c.made.object.visible = want.has(c);
        for (const c of near) { if (this.making >= 3) break; if (!c.made && !c.busy) this.spawnCreature(c); }
        const idle = crowd.filter((c) => c.made && !want.has(c));
        if (idle.length > CREATURE_KEEP) {
          for (const c of idle.sort((a, b) => b.d - a.d).slice(0, idle.length - CREATURE_KEEP)) { this.world.remove(c.made.object); c.made.dispose(); c.made = null; }
        }
      }
      const ms = dt * 1000;
      for (const c of crowd) if (c.made && c.made.object.visible) c.made.update(ms);
    }

    async spawnCreature(c) {
      c.busy = true; this.making++;
      try {
        const made = await V().core.makeCreature(this.T, this.packs, c.spec);
        if (!made) { c.failed = true; return; }
        if (this.disposed) { made.dispose(); return; }
        const o = made.object;
        o.position.set(c.x, this.floorAt(c.x, c.y), c.y);
        o.rotation.set(0, creatureYaw(c.dir), 0);
        o.visible = false;
        this.world.add(o);
        c.made = made;
        this.crowdT = 1;
      } catch (e) {
        c.failed = true;
        if (root.console) console.warn('[MabiWikiRegion] creature', c.kind, c.id, e);
      } finally { c.busy = false; this.making--; }
    }

    // The NPC or monster the pointer is on: the nearest shown one whose standing sphere (half its
    // height, at least its radius, around its middle) the pointer's ray passes through, unless the
    // ground or a prop is in front of it.
    creatureAt(e) {
      if (!this.crowd) return null;
      const T = this.T, rect = this.renderer.domElement.getBoundingClientRect();
      this.ray.setFromCamera(new T.Vector2(((e.clientX - rect.left) / rect.width) * 2 - 1, -((e.clientY - rect.top) / rect.height) * 2 + 1), this.camera);
      const ray = this.ray.ray, mid = new T.Vector3();
      let best = null, bd = Infinity;
      for (const c of this.crowd) {
        if (!c.made || !c.made.object.visible) continue;
        const h = c.made.height || 180, R = Math.max(c.made.radius || 40, h / 2);
        mid.set(c.x, c.made.object.position.y + h / 2, -c.y);
        if (ray.distanceSqToPoint(mid) > R * R) continue;
        const d = ray.origin.distanceTo(mid);
        if (d < bd) { bd = d; best = c; }
      }
      if (!best) return null;
      const wall = this.ray.intersectObjects(this.pickTargets(), false)[0];
      return wall && wall.distance < bd - 150 ? null : best;
    }

    // Its name (and page) as the page gives them (options.who(kind, id) -> { name, href }), else its id.
    creatureWho(c) { return (this.opts.who && this.opts.who(c.kind, c.id)) || null; }
    creatureName(c) { const w = this.creatureWho(c); return (w && w.name) || (c.kind === 'npc' ? c.id : c.kind === 'boss' ? 'Field boss' : 'Monster'); }

    // A small card by the pointer: the name, NPC or monster, and its page (options.open(href) leaves
    // the walker for it). null closes it.
    creatureCard(c, e) {
      const card = this.card;
      if (!c) { card.style.display = 'none'; return; }
      const w = this.creatureWho(c), r = this.box.getBoundingClientRect();
      card.innerHTML = '';
      card.append(el('b', { text: this.creatureName(c) }), el('span', { text: c.kind === 'npc' ? 'NPC' : c.kind === 'boss' ? 'Field boss' : 'Monster' }));
      // A field boss isn't always there: when it appears, from the data.
      if (c.when) card.append(el('span', { text: 'Appears ' + c.when }));
      if (w && w.href && this.opts.open) card.append(el('button', { type: 'button', text: 'Open its page', onclick: () => this.opts.open(w.href) }));
      card.append(el('button', { type: 'button', class: 'x', text: '×', title: 'Close', onclick: () => this.creatureCard(null) }));
      card.style.display = '';
      card.style.left = Math.min(r.width - 240, e.clientX - r.left + 12) + 'px';
      card.style.top = Math.min(r.height - 120, e.clientY - r.top + 12) + 'px';
    }

    // The height a creature at (x, y) stands at. Straight down through the props: the ground is the
    // drawn terrain, else (a room over filler, a street on a terrain block) the lowest upward face;
    // then the highest upward face from just under that to 200 above it (a raised floor, a deck, a
    // stage), else the ground itself (not a tree's canopy, not a roof). Up and down by the faces'
    // winding, as settle has it.
    floorAt(x, y) {
      const T = this.T, g = this.terrainAt(x, y, true);
      const ray = this.floorRay || (this.floorRay = new T.Raycaster());
      ray.set(new T.Vector3(x, this.top || 20000, -y), new T.Vector3(0, -1, 0));
      ray.far = Infinity;
      const m4 = new T.Matrix4(), mi = new T.Matrix4(), a = new T.Vector3(), b = new T.Vector3(), cc = new T.Vector3();
      const ups = [];
      for (const hit of ray.intersectObjects(this.pickProps.children, false)) {
        const o = hit.object;
        if (!hit.face) continue;
        o.getMatrixAt(hit.instanceId, mi);
        m4.multiplyMatrices(o.matrixWorld, mi);
        const pa = o.geometry.attributes.position;
        a.fromBufferAttribute(pa, hit.face.a).applyMatrix4(m4); b.fromBufferAttribute(pa, hit.face.b).applyMatrix4(m4); cc.fromBufferAttribute(pa, hit.face.c).applyMatrix4(m4);
        b.sub(a); cc.sub(a); b.cross(cc).normalize();
        if (b.y < -0.3) ups.push(hit.point.y);
      }
      const base = g != null ? g : ups.length ? Math.min(...ups) : null;
      if (base == null) return this.terrainAt(x, y, false) || 0;
      return Math.max(base, ...ups.filter((h) => h > base - 30 && h < base + 200));
    }

    // The ground's height at (x, y) between its plane's points (groundAt takes the nearest point).
    // shown: only where the plane's own ground is drawn, else null: not filler, and not a plane a
    // terrain block stands on (buildGround leaves those out: the block's model is the ground there,
    // at its own height; Dunbarton's paved streets stand 450 over their planes).
    terrainAt(x, y, shown) {
      for (const a of this.areas || []) {
        const px = Math.floor((x - a.x0) / PLANE), py = Math.floor((y - a.y0) / PLANE);
        if (px < 0 || py < 0 || px >= a.px || py >= a.py) continue;
        const p = a.planes[px][py];
        if (shown && (p.block || !this.planeShown(p))) return null;
        const fx = Math.min(3.999, (x - a.x0 - px * PLANE) / CELL), fy = Math.min(3.999, (y - a.y0 - py * PLANE) / CELL);
        const i = Math.floor(fx), j = Math.floor(fy), u = fx - i, v = fy - j, H = (ii, jj) => p.h[ii * 5 + jj];
        return (H(i, j) * (1 - u) + H(i + 1, j) * u) * (1 - v) + (H(i, j + 1) * (1 - u) + H(i + 1, j + 1) * u) * v;
      }
      return shown ? null : 0;
    }

    // Clicking hits a stand-in of each mesh that shares its positions, triangles and placements
    // but has no other attributes (the drawn meshes let go of theirs once uploaded).
    pickable(o, prop) {
      const T = this.T, g = new T.BufferGeometry();
      g.setAttribute('position', o.geometry.attributes.position);
      g.setIndex(o.geometry.index);
      g.boundingSphere = o.geometry.boundingSphere;
      let q;
      if (o.isInstancedMesh) {
        q = new T.InstancedMesh(g, this.pickMat, o.count);
        q.instanceMatrix = o.instanceMatrix;
        q.boundingSphere = o.boundingSphere;
      } else q = new T.Mesh(g, this.pickMat);
      q.matrixAutoUpdate = false;
      (prop ? this.pickProps : this.pickRoot).add(q);
      q.updateMatrixWorld(true);
    }

    dispose() {
      this.disposed = true;
      this.frames.stop();
      if (document.pointerLockElement === this.renderer.domElement) document.exitPointerLock();
      document.removeEventListener('pointerlockchange', this.onLock);
      document.removeEventListener('mousemove', this.onMove);
      document.removeEventListener('pointerup', this.onUp);
      document.removeEventListener('keydown', this.onKeyDown);
      document.removeEventListener('keyup', this.onKeyUp);
      root.removeEventListener('blur', this.onBlur);
      this.resizeObs.disconnect();
      // The Global color back to white for the pages' model viewers.
      V().core.setWalkerLight(null, null);
      if (this.sky) this.sky.texture.dispose();
      this.scene.traverse((o) => { if (o.geometry) o.geometry.dispose(); if (o.material) o.material.dispose(); });
      for (const t of this.textures.values()) Promise.resolve(t).then((x) => x && x.dispose && x.dispose());
      this.pickMat.dispose();
      this.renderer.dispose();
      this.renderer.domElement.remove();
      // Nothing of the region is kept (the page may hold on to the viewer object).
      this.world.clear(); this.pickRoot.clear(); this.pickProps.clear(); this.scene.clear();
      this.textures.clear();
      this.areas = null; this.tiles = null; this.hover = null;
    }
  }

  root.MabiWikiRegion = Object.assign(root.MabiWikiRegion || {}, {
    open,
    core: { readArea, readPlane, buildGround, tileUV, readTileIndex, regionFolder, areaFiles, propClasses, propModel, setSkeletons, propMatrix, PLANE, CELL, PATTERN,
      regionLight, regionAtmosphere, readRegionLight, sampleTable, blendWeather, d3dLight, readGradation, skyDome },
  });
})(typeof window !== 'undefined' ? window : globalThis);
