/* Mabinogi Character Simulator: Application Controller (app.js) */
(function (root) {
  'use strict';

  const S3D = root.MabiCharSim3D;
  const P = () => root.MabiPacks;

  const DEFAULT_KANAN_PORT = 47391;
  const LS_TEMPLATES_KEY = 'MabiCharSim.Templates.v1';

  const RACES = [
    { id: 10001, key: 'human_f', raceTag: 'human', gender: 1, label: 'Human F', defaultFace: 3900, defaultHair: 3001 },
    { id: 10002, key: 'human_m', raceTag: 'human', gender: 2, label: 'Human M', defaultFace: 4900, defaultHair: 4001 },
    { id: 9001,  key: 'elf_f',   raceTag: 'elf',   gender: 1, label: 'Elf F',   defaultFace: 5900, defaultHair: 3001 },
    { id: 9002,  key: 'elf_m',   raceTag: 'elf',   gender: 2, label: 'Elf M',   defaultFace: 6900, defaultHair: 4001 },
    { id: 8001,  key: 'giant_f', raceTag: 'giant', gender: 1, label: 'Giant F', defaultFace: 7900, defaultHair: 7001 },
    { id: 8002,  key: 'giant_m', raceTag: 'giant', gender: 2, label: 'Giant M', defaultFace: 8900, defaultHair: 8001 },
  ];

  // Canonical equipment pockets shown in the Equipment Rack & Item Browser.
  // Weapon slots switch dynamically between Set I (10/12) and Set II (11/13) via activeEquipSlots().
  const EQUIP_SLOTS = [
    { pocket: 8,  key: 'head',    label: 'Head / Hat',   shortLabel: 'Head' },
    { pocket: 5,  key: 'clothes', label: 'Clothes',      shortLabel: 'Clothes' },
    { pocket: 6,  key: 'gloves',  label: 'Gloves',       shortLabel: 'Gloves' },
    { pocket: 7,  key: 'shoes',   label: 'Shoes',        shortLabel: 'Shoes' },
    { pocket: 9,  key: 'robe',    label: 'Robe / Wings', shortLabel: 'Robe' },
    { pocket: 10, key: 'rhand',   label: 'Right-Hand',   shortLabel: 'Right-Hand' },
    { pocket: 12, key: 'lhand',   label: 'Left-Hand',    shortLabel: 'Left-Hand' },
    { pocket: 48, key: 'faceacc', label: 'Face Acc',     shortLabel: 'Face Acc' },
    { pocket: 90, key: 'tail',    label: 'Tail',         shortLabel: 'Tail' },
  ];

  // All persisted & live-synced equipment pockets (includes both Weapon Set I [10/12] and Set II [11/13]).
  const ALL_EQUIP_POCKETS = [8, 5, 6, 7, 9, 10, 12, 11, 13, 48, 90];

  function weaponPockets(setIdx) {
    return setIdx === 1
      ? { idx: 1, label: 'II', r: 11, l: 13 }
      : { idx: 0, label: 'I',  r: 10, l: 12 };
  }
  function isRightWeaponPocket(p) { return p === 10 || p === 11; }
  function isLeftWeaponPocket(p)  { return p === 12 || p === 13; }
  function isWeaponPocket(p)      { return p === 10 || p === 11 || p === 12 || p === 13; }

  // Approximate MabiPro age -> height scale mapping (age 10..17+)
  const AGE_HEIGHT = { 10: 0.72, 11: 0.76, 12: 0.80, 13: 0.84, 14: 0.88, 15: 0.92, 16: 0.96, 17: 1.00 };

  const $ = (id) => document.getElementById(id);

  // ======================================================================================
  // IndexedDB Helper (reuses MabiWiki3D's folder handle if present!)
  // ======================================================================================

  function openIdb() {
    return new Promise((res, rej) => {
      try {
        const req = indexedDB.open('MabiWiki3D', 1);
        req.onupgradeneeded = () => {
          if (!req.result.objectStoreNames.contains('kv')) req.result.createObjectStore('kv');
        };
        req.onsuccess = () => res(req.result);
        req.onerror = () => rej(req.error);
      } catch (e) { rej(e); }
    });
  }

  async function idbGet(key) {
    const db = await openIdb();
    return new Promise((res, rej) => {
      const tx = db.transaction('kv', 'readonly');
      const r = tx.objectStore('kv').get(key);
      r.onsuccess = () => res(r.result);
      r.onerror = () => rej(r.error);
    });
  }

  async function idbSet(key, val) {
    const db = await openIdb();
    return new Promise((res, rej) => {
      const tx = db.transaction('kv', 'readwrite');
      tx.objectStore('kv').put(val, key);
      tx.oncomplete = () => res();
      tx.onerror = () => rej(tx.error);
    });
  }

  // ======================================================================================
  // Kanan HTTP Pack Adapter (zero folder picking when launched from Kanan!)
  // ======================================================================================

  class KananHttpPacks {
    constructor(baseUrl, entryList) {
      this.baseUrl = baseUrl.replace(/\/$/, '');
      this.entries = new Map();
      for (const name of entryList) {
        this.entries.set(name, { name, seed: 0, size: 0 });
      }
      this._cache = new Map();
      this._textCache = new Map();
    }
    has(name) { return this.entries.has((name || '').toLowerCase().replace(/\\/g, '/')); }
    entry(name) { return this.entries.get((name || '').toLowerCase().replace(/\\/g, '/')) || null; }
    names() { return [...this.entries.keys()]; }
    once(key, make) {
      if (!this._cache.has(key)) {
        const val = make();
        this._cache.set(key, val);
        if (val && typeof val.then === 'function') {
          val.catch(() => { if (this._cache.get(key) === val) this._cache.delete(key); });
        }
      }
      return this._cache.get(key);
    }
    async read(name) {
      const k = (name || '').toLowerCase().replace(/\\/g, '/');
      if (!this.entries.has(k)) return null;
      const resp = await fetch(this.baseUrl + '/api/pack/' + encodeURIComponent(k));
      if (!resp.ok) return null;
      return new Uint8Array(await resp.arrayBuffer());
    }
    async text(name) {
      const k = (name || '').toLowerCase().replace(/\\/g, '/');
      if (this._textCache.has(k)) return this._textCache.get(k);
      const b = await this.read(k);
      const t = b ? P().asText(b) : null;
      if (t && t.length < 4 * 1024 * 1024) this._textCache.set(k, t);
      return t;
    }
  }

  // ======================================================================================
  // State & DB Storage
  // ======================================================================================

  const state = {
    packs: null,
    kananBase: null,        // e.g. 'http://127.0.0.1:47391' when connected
    kananOnline: false,
    kananCharName: '',
    hasAppliedToGame: false,
    enforceRestrictions: true,

    // Parsed Game DB
    db: {
      races: new Map(),         // raceId -> row
      palette: new Map(),       // 0..255 -> #rrggbb
      skinColors: [],           // [{ id, name, hex }]
      hairColors: [],           // [{ id, name, hex }]
      eyeColors: [],            // [{ id, name, hex }]
      maleHairs: [],            // [{ id, name, icon, allow }]
      femaleHairs: [],
      maleFaces: [],
      femaleFaces: [],
      eyes: [],                 // [{ id, name, icon, texIdx }]
      mouths: [],               // [{ id, name, icon, texIdx }]
      itemsById: new Map(),     // id -> item object
      wearableItems: [],        // all classified equipment & weapon items
      socialDesc: new Map(),    // lower name -> { name, localname, allowRace }
      motionClasses: new Map(), // classLower -> { classifier, parent, props: [{ cat, elem, val }] }
      guiDds: new Map(),        // lower basename -> pack path (for charmake & item icons)
    },

    // Current Character Configuration
    char: {
      name: 'New Character',
      raceId: 10001,
      age: 17,
      scales: { height: 1.0, fatness: 1.0, upper: 1.0, lower: 1.0 },
      skinColorId: 16,
      skinHex: '#f2d4c0',
      faceId: 3900,
      hairId: 3001,
      hairColorId: 0,
      hairHex: '#2f2822',
      eyeType: 0,
      eyeColorId: 3,
      eyeHex: '#2c5b9e',
      mouthType: 0,
      activeWeaponSet: 0, // 0 = Set I (10/12), 1 = Set II (11/13)
      hoodUp: false,
      spreadWings: true,
      effectsEnabled: true,
      // pocket -> { id, colors: [hex1, hex2, hex3], defaults: [hex1, hex2, hex3], presets: [[],[],[]] }
      slots: {},
    },

    // Per-race/gender complete character selection state (appearance + equips + dyes, persisted in localStorage)
    raceProfiles: {},

    selectedPocket: 5,
    browserSlotFilter: '5',
    browserPage: 1,
    animCategory: 'standard',
    currentAnimPath: null,
    currentAnimLabel: 'Standing',
    currentAnimAuto: true,
    availableAnims: [],
    viewport: null,
    rebuildPending: false,
    activeTemplateId: null,
    savedTemplatesCache: null,
    rebuildQueued: false,
    iconUrlCache: new Map(),
    iconQueue: [],
    iconBusy: 0,
  };

  // ======================================================================================
  // Toast & Modal Helpers
  // ======================================================================================

  let toastTimer = 0;
  function showToast(msg, kind) {
    const el = $('stageToast');
    el.textContent = msg;
    el.className = 'stage-toast' + (kind ? ' ' + kind : '');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.add('hidden'), 3200);
  }

  function setSetupProgress(msg, pct, showPicker) {
    $('setupMsg').textContent = msg;
    const pw = $('setupProgress');
    if (pct != null) {
      pw.classList.remove('hidden');
      $('setupProgressBar').style.width = Math.max(0, Math.min(100, pct)) + '%';
    } else {
      pw.classList.add('hidden');
    }
    $('setupActions').classList.toggle('hidden', !showPicker);
    $('setupHint').classList.toggle('hidden', !showPicker);
  }

  // ======================================================================================
  // Live Kanan Connection
  // ======================================================================================

  async function detectKananBridge() {
    const candidates = [];
    if (location.protocol === 'http:' && (location.hostname === '127.0.0.1' || location.hostname === 'localhost')) {
      candidates.push(location.origin);
    }
    const def = 'http://127.0.0.1:' + DEFAULT_KANAN_PORT;
    if (!candidates.includes(def)) candidates.push(def);

    for (const url of candidates) {
      try {
        const ctrl = new AbortController();
        const tm = setTimeout(() => ctrl.abort(), 1200);
        const r = await fetch(url + '/api/ping', { signal: ctrl.signal });
        clearTimeout(tm);
        if (r.ok) {
          const j = await r.json();
          if (j && j.ok) {
            state.kananBase = url;
            setKananOnline(true, j);
            return j;
          }
        }
      } catch (e) {}
    }
    setKananOnline(false, null);
    return null;
  }

  function setKananOnline(online, info) {
    state.kananOnline = !!online;
    const pill = $('kananStatus');
    const txt = $('kananStatusText');
    pill.classList.toggle('online', state.kananOnline);
    pill.classList.toggle('offline', !state.kananOnline);
    const inGame = online && info && info.inGame;
    txt.textContent = !online ? 'Offline' : inGame ? ('Live: ' + (info.name || 'In Game')) : 'Client Connected (Char Select)';
    $('btnLoadGame').disabled = !online;
    $('btnApplyGame').disabled = !online;
    $('btnRevertGame').disabled = !online;
    if (info && info.applied) state.hasAppliedToGame = true;
  }

  async function pollKanan() {
    if (!state.kananBase) {
      await detectKananBridge();
      return;
    }
    try {
      const r = await fetch(state.kananBase + '/api/ping');
      if (r.ok) {
        const j = await r.json();
        setKananOnline(true, j);
        return;
      }
    } catch (e) {}
    setKananOnline(false, null);
  }

  // ======================================================================================
  // Pack Opening (Kanan HTTP Bridge OR Local Folder / .pack Picker)
  // ======================================================================================

  async function packFilesFromDir(dirHandle) {
    const out = [];
    async function scan(h, depth) {
      for await (const [name, entry] of h.entries()) {
        if (entry.kind === 'file' && /\.pack$/i.test(name)) {
          out.push(await entry.getFile());
        } else if (entry.kind === 'directory' && depth === 0 && name.toLowerCase() === 'package') {
          await scan(entry, 1);
        }
      }
    }
    await scan(dirHandle, 0);
    return out;
  }

  async function openPacksFromFiles(files) {
    const packsOnly = [...files].filter((f) => /\.pack$/i.test(f.name));
    if (!packsOnly.length) {
      setSetupProgress('No .pack files found in that folder. Pick your Mabinogi folder or its package folder.', null, true);
      return;
    }
    setSetupProgress('Indexing ' + packsOnly.length + ' pack file(s)...', 12, false);
    const packs = await P().Packs.open(packsOnly);
    if (!packs.has('db/itemdb.xml')) {
      setSetupProgress('Those packs do not contain db/itemdb.xml. Pick your Mabinogi package folder.', null, true);
      return;
    }
    await bootWithPacks(packs);
  }

  async function tryAutoBoot() {
    setSetupProgress('Checking for live game client...', 8, false);
    const ping = await detectKananBridge();

    // If served directly from Kanan's loopback server (or Kanan exposes pack streaming), load directly!
    if (ping && ping.hasPacks && state.kananBase) {
      try {
        setSetupProgress('Loading game file index from live client...', 15, false);
        const r = await fetch(state.kananBase + '/api/pack-list');
        if (r.ok) {
          const list = await r.json();
          if (Array.isArray(list) && list.length > 100) {
            const packs = new KananHttpPacks(state.kananBase, list);
            await bootWithPacks(packs, true);
            return;
          }
        }
      } catch (e) {
        console.warn('[MabiCharSim] Kanan pack bridge fallback:', e);
      }
    }

    // Try reusing MabiWiki's saved folder handle (Chromium File System Access API)
    if (root.showDirectoryPicker) {
      try {
        const handle = await idbGet('folder');
        if (handle) {
          const perm = await handle.queryPermission({ mode: 'read' });
          if (perm === 'granted') {
            setSetupProgress('Opening saved Mabinogi folder...', 10, false);
            const files = await packFilesFromDir(handle);
            if (files.length) {
              await openPacksFromFiles(files);
              return;
            }
          }
        }
      } catch (e) {}
    }

    setSetupProgress('Choose your Mabinogi folder (or its package folder) to load character models, items, dyes, and animations.', null, true);
  }

  // ======================================================================================
  // DB Parsing
  // ======================================================================================

  async function loadTextTable(packs, base) {
    const map = new Map();
    const prefixes = ['local/xml/', 'xml/'];
    const locales = ['english', 'usa', 'japan', 'korea'];
    let text = null;
    for (const pre of prefixes) {
      for (const loc of locales) {
        const p = pre + base + '.' + loc + '.txt';
        if (packs.has(p)) { text = await packs.text(p); if (text) break; }
      }
      if (text) break;
    }
    if (!text) return map;
    const lines = text.split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      const tab = line.indexOf('\t');
      if (tab > 0) map.set(line.slice(0, tab).trim(), line.slice(tab + 1).trim());
    }
    return map;
  }

  function resolveLT(str, table, prefix) {
    if (!str) return '';
    const s = S3D.decodeEntities(str);
    return s.replace(/_LT\[([^\]]+)\]/g, (_, key) => {
      const k = key.startsWith(prefix) ? key.slice(prefix.length) : key.split('.').pop();
      return table.get(k) || key;
    });
  }

  function classifyItemPocket(row) {
    const id = +row.ID;
    const cat = (row.Category || '').toLowerCase();
    const sid = (row.StringID || '').toLowerCase();
    const combined = cat + ' ' + sid;
    const hasMesh = !!(row.File_FemaleMesh || row.File_MaleMesh || row.File_GiantMesh || row.File_FemaleGiantMesh);
    if (!hasMesh) return null;

    // Face & Hair items are handled in Appearance tab (still indexed in itemsById)
    if (cat.includes('/face/') || (id >= 3900 && id < 4000) || (id >= 4900 && id < 5000) ||
        (id >= 5900 && id < 6000) || (id >= 6900 && id < 7000) || (id >= 7900 && id < 8000) || (id >= 8900 && id < 9000)) {
      return 3;
    }
    if (cat.includes('/hair/') || (id >= 3000 && id < 3900) || (id >= 4000 && id < 4900) ||
        (id >= 5000 && id < 5900) || (id >= 6000 && id < 6900) || (id >= 7000 && id < 7900) || (id >= 8000 && id < 8900)) {
      return 4;
    }

    if (combined.includes('/tail/')) return 90;
    if (combined.includes('/face_accessory/') || combined.includes('/glasses/') || combined.includes('/eye_patch/') || combined.includes('/mask/')) return 48;
    if (combined.includes('/robe/') || combined.includes('/wing/') || combined.includes('/wings/') || combined.includes('/mantle/') || combined.includes('/cloak/') || (row.XML && row.XML.includes('spread_wing_mesh'))) return 9;

    // Authoritative MabiPro Attr_Type mapping (0=Clothes, 1=Head, 2=Gloves, 3=Shoes, 11/14=Left-Hand, 12=Robe)
    const at = String(row.Attr_Type || '').trim();
    if (at === '12') return 9;
    if (at === '3') return 7;
    if (at === '2') return 6;
    if (at === '1') return 8;
    if (at === '0') return 5;
    if (at === '11' || at === '14') return 12;

    if (combined.includes('/headgear/') || combined.includes('/helmet/') || combined.includes('/hat/') || combined.includes('/cap/') || combined.includes('/wig/') || combined.includes('/hairband/')) return 8;
    if (combined.includes('/glove/') || combined.includes('/gauntlet/') || combined.includes('/bracelet/')) return 6;
    if (combined.includes('/shoes/') || combined.includes('/boot/') || combined.includes('/greave/') || combined.includes('/foot/')) return 7;
    if (combined.includes('/shield/') || combined.includes('/book/') || combined.includes('/arrow/') || combined.includes('/bolt/') || combined.includes('/quiver/')) return 12;
    if (combined.includes('/armor/') || combined.includes('/cloth/') || combined.includes('/clothes/') || combined.includes('/outfit/') || combined.includes('/dress/') || combined.includes('/wear/')) return 5;
    if (combined.includes('/weapon/') || combined.includes('/tool/') || combined.includes('/equiptool/') || combined.includes('/instrument/') ||
        combined.includes('/sword/') || combined.includes('/bow/') || combined.includes('/wand/') || combined.includes('/staff/') ||
        combined.includes('/cylinder/') || combined.includes('/lance/') || combined.includes('/axe/') || combined.includes('/blunt/') ||
        combined.includes('/knuckle/') || combined.includes('/dualgun/') || combined.includes('/marionette/') || combined.includes('/shuriken/') ||
        at === '7' || at === '8' || at === '9' || at === '10' || row.App_AnimationType) {
      return 10;
    }
    // Fallback by App_WearType
    if (row.App_WearType && /^[a-z]{2}/i.test(row.App_WearType)) return 5;
    if (row.App_WearType && /^\d{2}/.test(row.App_WearType)) return 8;
    return null;
  }

  function itemRestrictions(row, pocket) {
    const cat = ((row.Category || '') + ' ' + (row.StringID || '')).toLowerCase();
    const races = new Set(['human', 'elf', 'giant']);
    const genders = new Set([1, 2]); // 1 female, 2 male

    // Explicit race tags & authoritative Attr_RaceFilter (e.g. "/human/ | /giant/")
    const rf = (row.Attr_RaceFilter || '').toLowerCase();
    if (rf && (rf.includes('/human/') || rf.includes('/elf/') || rf.includes('/giant/'))) {
      if (!rf.includes('/human/')) races.delete('human');
      if (!rf.includes('/elf/')) races.delete('elf');
      if (!rf.includes('/giant/')) races.delete('giant');
    }
    if (cat.includes('/human_only/') || cat.includes('/only_human/')) { races.delete('elf'); races.delete('giant'); }
    if (cat.includes('/elf_only/') || cat.includes('/only_elf/')) { races.delete('human'); races.delete('giant'); }
    if (cat.includes('/giant_only/') || cat.includes('/only_giant/')) { races.delete('human'); races.delete('elf'); }
    if (cat.includes('/human_giant_only/')) races.delete('elf');
    if (cat.includes('/not_giant/') || cat.includes('/unable_giant/')) races.delete('giant');
    if (cat.includes('/not_elf/') || cat.includes('/unable_elf/')) races.delete('elf');
    if (cat.includes('/not_human/') || cat.includes('/unable_human/')) races.delete('human');

    // Mesh presence hints (armor/clothes/gloves/shoes without Giant mesh aren't giant-wearable;
    // weapons/hats/robes/accessories often share File_MaleMesh / File_FemaleMesh across all races)
    const hasHF = !!(row.File_FemaleMesh && row.File_FemaleMesh.trim());
    const hasHM = !!(row.File_MaleMesh && row.File_MaleMesh.trim());
    const hasGF = !!(row.File_FemaleGiantMesh && row.File_FemaleGiantMesh.trim());
    const hasGM = !!(row.File_GiantMesh && row.File_GiantMesh.trim());

    const needsGiantMesh = (pocket === 5 || pocket === 6 || pocket === 7);
    if (needsGiantMesh && !hasGF && !hasGM) races.delete('giant');
    if (!hasHF && !hasHM) { races.delete('human'); races.delete('elf'); }
    if (cat.includes('/female/') && !cat.includes('/male/')) genders.delete(2);
    if (cat.includes('/male/') && !cat.includes('/female/')) genders.delete(1);
    if (!hasHF && !hasGF) genders.delete(1);
    if (!hasHM && !hasGM) genders.delete(2);

    // Weapon handedness classification (Mabinogi rules including Giant 2H-with-shield!)
    const at = String(row.Attr_Type || '');
    const isShield = (at === '11' || cat.includes('/shield/')) && !cat.includes('/twohand/');
    const isAmmo = at === '14' || cat.includes('/arrow/') || cat.includes('/bolt/');
    const isBow = cat.includes('/bow/') || cat.includes('/crossbow/');
    const isAlwaysBothHands =
      cat.includes('/knuckle/') || cat.includes('/giant_knuckle/') || cat.includes('/dualgun/') ||
      cat.includes('/staff/') || cat.includes('/instrument/') || cat.includes('/atlatl/') ||
      cat.includes('/no_shield/') || (cat.includes('/twohand/') && cat.includes('/shield/'));
    const isTwoHandTag = at === '8' || at === '10' || cat.includes('/twohand/') || isAlwaysBothHands;
    const isGiantOneHand2H = !isAlwaysBothHands && !isBow && isTwoHandTag && (
      cat.includes('/giant_onehand/') || cat.includes('/giant_full_swing/') ||
      cat.includes('/sword/') || cat.includes('/two_handed_sword/') || cat.includes('/great_sword/') ||
      cat.includes('/blade/') || cat.includes('/edged/') || cat.includes('/axe/') ||
      cat.includes('/blunt/') || cat.includes('/hammer/') || cat.includes('/lance/')
    );
    const isOneHand = !isTwoHandTag && !isBow && !isShield && !isAmmo &&
      (at === '7' || cat.includes('/onehand/') || cat.includes('/1h/') || cat.includes('/righthand/'));
    return { races, genders, isOneHand, isTwoHandTag, isAlwaysBothHands, isGiantOneHand2H, isBow, isShield, isAmmo };
  }

  // Returns how an equipped Right-Hand (pocket 10) item interacts with Left-Hand (pocket 12):
  //   'two_hand'        -> occupies both hands (Left-Hand must be empty)
  //   'bow'             -> occupies both hands except Arrows/Bolts in Left-Hand
  //   'giant_1h_shield' -> Giant can hold this 2H melee/lance with a Shield in Left-Hand
  //   'one_hand'        -> normal 1H weapon (Left-Hand free for shield/book/dual-wield)
  function rightHandMode(item, raceTag) {
    if (!item || !item.restr) return 'one_hand';
    const r = item.restr;
    if (r.isBow) return 'bow';
    if (r.isAlwaysBothHands) return 'two_hand';
    if (r.isTwoHandTag) {
      if (raceTag === 'giant' && r.isGiantOneHand2H) return 'giant_1h_shield';
      return 'two_hand';
    }
    return 'one_hand';
  }

  function activeWeaponPockets() {
    return weaponPockets(state.char.activeWeaponSet);
  }

  function activeEquipSlots() {
    const ws = activeWeaponPockets();
    return EQUIP_SLOTS.map((sl) => {
      if (sl.pocket === 10) return { ...sl, pocket: ws.r, label: 'Right-Hand ' + ws.label, shortLabel: 'Right-Hand' };
      if (sl.pocket === 12) return { ...sl, pocket: ws.l, label: 'Left-Hand ' + ws.label,  shortLabel: 'Left-Hand' };
      return sl;
    });
  }

  function slotMetaForPocket(pocket) {
    if (pocket === 10) return { pocket: 10, key: 'rhand', label: 'Right-Hand I',  shortLabel: 'Right-Hand' };
    if (pocket === 12) return { pocket: 12, key: 'lhand', label: 'Left-Hand I',   shortLabel: 'Left-Hand' };
    if (pocket === 11) return { pocket: 11, key: 'rhand', label: 'Right-Hand II', shortLabel: 'Right-Hand' };
    if (pocket === 13) return { pocket: 13, key: 'lhand', label: 'Left-Hand II',  shortLabel: 'Left-Hand' };
    return EQUIP_SLOTS.find((x) => x.pocket === pocket) || null;
  }

  function syncWeaponSlotSelectionToActiveSet() {
    const ws = activeWeaponPockets();
    if (isRightWeaponPocket(state.selectedPocket)) state.selectedPocket = ws.r;
    else if (isLeftWeaponPocket(state.selectedPocket)) state.selectedPocket = ws.l;

    if (state.browserSlotFilter !== 'all') {
      const f = +state.browserSlotFilter;
      if (isRightWeaponPocket(f)) state.browserSlotFilter = String(ws.r);
      else if (isLeftWeaponPocket(f)) state.browserSlotFilter = String(ws.l);
    }
  }

  function updateWeaponSetToggleUI() {
    const active = state.char.activeWeaponSet === 1 ? 1 : 0;
    const hasSet0 = !!(state.char.slots[10] || state.char.slots[12]);
    const hasSet1 = !!(state.char.slots[11] || state.char.slots[13]);
    document.querySelectorAll('.wset-btn').forEach((btn) => {
      btn.classList.toggle('active', +btn.dataset.wset === active);
    });
    document.querySelectorAll('[data-wset-dot="0"]').forEach((dot) => {
      dot.classList.toggle('hidden', !hasSet0);
    });
    document.querySelectorAll('[data-wset-dot="1"]').forEach((dot) => {
      dot.classList.toggle('hidden', !hasSet1);
    });
  }

  async function setActiveWeaponSet(nextSet) {
    const target = nextSet === 1 ? 1 : 0;
    if (state.char.activeWeaponSet === target) return;
    state.char.activeWeaponSet = target;
    syncWeaponSlotSelectionToActiveSet();
    saveCurrentRaceProfile();
    updateWeaponSetToggleUI();
    renderEquipRack();
    renderSlotFilterBar();
    renderDyePanel();
    renderItemBrowser();
    rebuildAnimationList(true, true);
    await scheduleRebuild(true);
  }

  function enforceWeaponHandedness(changedPocket) {
    if (!state.enforceRestrictions) return;
    const raceTag = currentRaceMeta().raceTag;
    const isSet2 = changedPocket === 11 || changedPocket === 13;
    const rPocket = isSet2 ? 11 : 10;
    const lPocket = isSet2 ? 13 : 12;
    const rSlot = state.char.slots[rPocket];
    const lSlot = state.char.slots[lPocket];
    const rItem = rSlot && state.db.itemsById.get(rSlot.id);
    const lItem = lSlot && state.db.itemsById.get(lSlot.id);
    if (!rItem || !lItem) return;

    const mode = rightHandMode(rItem, raceTag);
    const lRestr = lItem.restr || {};
    let conflict = false;
    if (mode === 'two_hand') conflict = true;
    else if (mode === 'bow' && !lRestr.isAmmo) conflict = true;
    else if (mode === 'giant_1h_shield' && !lRestr.isShield) conflict = true;
    else if (mode === 'one_hand' && raceTag === 'elf' && lItem.pocket === 10) conflict = true;

    if (conflict) {
      if (changedPocket === lPocket) delete state.char.slots[rPocket];
      else delete state.char.slots[lPocket];
    }
  }

  async function parseAllDatabases(packs) {
    const db = state.db;

    setSetupProgress('Indexing textures & icons...', 22, false);
    for (const n of packs.entries.keys()) {
      if (!n.endsWith('.dds')) continue;
      if (n.startsWith('gfx/gui/') || n.startsWith('gfx/image/')) {
        const base = n.slice(n.lastIndexOf('/') + 1, -4).toLowerCase();
        // Prefer direct gfx/image/<base>.dds for item icons if multiple exist
        if (!db.guiDds.has(base) || n === 'gfx/image/' + base + '.dds') db.guiDds.set(base, n);
      }
    }

    setSetupProgress('Loading palettes & character styles...', 35, false);
    db.palette = await S3D.sysPalette(packs);

    const [ltStyle, ltFace, ltSocial, ltItem] = await Promise.all([
      loadTextTable(packs, 'characterstyle'),
      loadTextTable(packs, 'faceemotion2'),
      loadTextTable(packs, 'socialmotiondesc'),
      loadTextTable(packs, 'itemdb'),
    ]);

    // 1. Races
    const raceXml = await packs.text('db/race.xml') || '';
    for (const r of RACES) {
      const m = new RegExp('<Race\\b[^>]*\\bID="' + r.id + '"[^>]*>').exec(raceXml);
      if (m) db.races.set(r.id, S3D.attrs(m[0]));
    }

    // 2. CharacterStyleAllow (race filters for hair/face)
    const allowMap = new Map();
    const allowXml = await packs.text('db/characterstyleallow.xml') || '';
    for (const m of allowXml.matchAll(/<StyleAllow\b([^>]*)>/g)) {
      const a = S3D.attrs(m[1]);
      if (a.ID) allowMap.set(+a.ID, (a.RaceFilter || '').toLowerCase());
    }

    // 3. CharacterStyle
    const styleXml = await packs.text('db/characterstyle.xml') || '';
    const parseStyleSection = (tag) => {
      const m = new RegExp('<' + tag + '>([\\s\\S]*?)</' + tag + '>').exec(styleXml);
      if (!m) return [];
      const out = [];
      for (const sm of m[1].matchAll(/<CharacterStyle\b([^>]*)>/g)) {
        const a = S3D.attrs(sm[1]);
        const id = +a.ID;
        const name = resolveLT(a.Name || '', ltStyle, 'xml.characterstyle.');
        out.push({ id, name: name && name !== '...' ? name : ('Style #' + id), icon: (a.Icon || '').toLowerCase(), allow: allowMap.get(id) || '' });
      }
      return out;
    };

    db.maleHairs = parseStyleSection('MaleHairStyle');
    db.femaleHairs = parseStyleSection('FemaleHairStyle');
    db.maleFaces = parseStyleSection('MaleFace');
    db.femaleFaces = parseStyleSection('FemaleFace');

    db.skinColors = parseStyleSection('SkinColor').map((s) => ({
      ...s, hex: db.palette.get(s.id) || '#f2d4c0',
    }));
    db.eyeColors = parseStyleSection('EyeColor').map((s) => ({
      ...s, hex: db.palette.get(s.id) || '#3b6ea5',
    }));
    db.hairColors = parseStyleSection('HairColor').map((s) => ({
      ...s,
      hex: s.id < 256 ? (db.palette.get(s.id) || '#4a3525') : S3D.hexColor(s.id & 0xffffff),
    }));

    // 4. FaceEmotion2 (Eyes & Mouths, preserving FaceId ranges for Giant Male/Female UV maps!)
    const parseFaceIdSet = (str) => {
      if (!str || !str.trim()) return null;
      const set = new Set();
      for (const tok of str.split(',')) {
        const s = tok.trim();
        if (!s) continue;
        const rng = /^(\d+)\s*~\s*(\d+)$/.exec(s);
        if (rng) {
          const a = +rng[1], b = +rng[2];
          for (let v = a; v <= b && v - a < 200; v++) set.add(v);
        } else if (/^\d+$/.test(s)) {
          set.add(+s);
        }
      }
      return set.size ? set : null;
    };
    const faceXml = await packs.text('db/faceemotion2.xml') || '';
    const parseEmotions = (tag) => {
      const m = new RegExp('<' + tag + '>([\\s\\S]*?)</' + tag + '>').exec(faceXml);
      if (!m) return [];
      const out = [];
      for (const em of m[1].matchAll(/<Emotion\b([^>]*)>/g)) {
        const a = S3D.attrs(em[1]);
        const id = +a.ID;
        const name = resolveLT(a.Name || '', ltFace, 'xml.faceemotion2.');
        out.push({
          id,
          name: name || ('Style #' + id),
          icon: (a.Icon || '').toLowerCase(),
          texIdx: +(a.integer1 || 0),
          faceIds: parseFaceIdSet(a.FaceId || ''),
        });
      }
      return out;
    };
    db.eyes = parseEmotions('EyeEmotionList');
    db.mouths = parseEmotions('MouthEmotionList');

    // 5. ItemDB
    setSetupProgress('Parsing item database...', 55, false);
    const itemXml = await packs.text('db/itemdb.xml') || '';
    const reItem = /<Mabi_Item\b([^>]*)>/g;
    let m;
    while ((m = reItem.exec(itemXml)) !== null) {
      const raw = m[1];
      // Fast pre-filter: skip items with no worn mesh attributes at all
      if (!raw.includes('File_FemaleMesh=') && !raw.includes('File_MaleMesh=') &&
          !raw.includes('File_GiantMesh=') && !raw.includes('File_FemaleGiantMesh=')) continue;
      const a = S3D.attrs(raw);
      const id = +a.ID;
      if (!id) continue;
      const pocket = classifyItemPocket(a);
      const name = resolveLT(a.Text_Name1 || a.Text_Name0 || '', ltItem, 'xml.itemdb.') || ('Item #' + id);
      // Resolve File_InvImage exactly like MabiWiki images.js (semicolon-delimited with optional <cond> tags)
      let invIcon = '';
      if (a.File_InvImage) {
        for (let part of a.File_InvImage.split(';')) {
          part = part.split('<')[0].trim().toLowerCase();
          if (!part) continue;
          if (packs.has('gfx/image/' + part + '.dds') || db.guiDds.has(part)) {
            invIcon = part;
            break;
          }
        }
      }
      const xmlAttrs = a.XML ? S3D.attrs(S3D.decodeEntities(a.XML)) : null;
      const item = {
        id,
        name,
        nameLower: name.toLowerCase(),
        pocket,
        row: a,
        xmlAttrs,
        icon: invIcon,
        restr: itemRestrictions(a, pocket),
      };
      db.itemsById.set(id, item);
      if (pocket && pocket !== 3 && pocket !== 4) {
        db.wearableItems.push(item);
      }
    }
    const isPlaceholder = (n) => /^\((?:temp|not used|임시)\)/i.test(n);
    db.wearableItems.sort((a, b) => (isPlaceholder(a.name) - isPlaceholder(b.name)) || a.name.localeCompare(b.name));

    // 6. Social Motions & Motion DB (Player classes only — super fast!)
    setSetupProgress('Parsing player gestures & animations...', 78, false);
    const smXml = await packs.text('db/socialmotiondesc.xml') || '';
    for (const sm of smXml.matchAll(/<Motion\b([^>]*)>/g)) {
      const a = S3D.attrs(sm[1]);
      if (!a.name) continue;
      const loc = resolveLT(a.localname || a.name, ltSocial, 'xml.socialmotiondesc.');
      db.socialDesc.set(a.name.toLowerCase(), {
        name: a.name,
        label: loc && !loc.includes('_LT[') ? loc : a.name,
        allowRace: a.allow_race || '',
      });
    }

    const motXml = await packs.text('db/motion.xml') || '';
    let at = motXml.indexOf('<Motion ');
    const reProp = /<Property\s+Category="([^"]*)"\s+Element="([^"]*)"\s+Value="([^"]*)"/g;
    while (at >= 0) {
      const next = motXml.indexOf('<Motion ', at + 8);
      const headEnd = motXml.indexOf('>', at);
      const head = S3D.attrs(motXml.slice(at, headEnd));
      const clsStr = head.Classifier || '';
      if (/^(Human|Elf|Giant)\//i.test(clsStr) && head.Class) {
        const block = motXml.slice(headEnd, next < 0 ? motXml.length : next);
        const props = [];
        let pm;
        reProp.lastIndex = 0;
        while ((pm = reProp.exec(block)) !== null) {
          props.push({ cat: pm[1], elem: pm[2], val: pm[3] });
        }
        db.motionClasses.set(head.Class.toLowerCase(), {
          classifier: clsStr.toLowerCase().split('/'),
          parent: (head.Parent_Class || '').toLowerCase(),
          props,
        });
      }
      at = next;
    }

    // Pre-warm materials + colormaps
    setSetupProgress('Preparing 3D materials & dye tables...', 92, false);
    await Promise.all([S3D.materials(packs), S3D.colorMaps(packs)]);
  }

  // ======================================================================================
  // Icon Decoding (Lazy DDS -> DataURL via canvas, with MabiWiki item icon compositing)
  // ======================================================================================

  const _LIN = new Float32Array(4097);
  const _SRGB = new Uint8Array(4097);
  for (let i = 0; i <= 4096; i++) {
    const x = i / 4096;
    _LIN[i] = Math.pow(x, 2.2);
    _SRGB[i] = Math.round(Math.pow(x, 1 / 2.2) * 255);
  }
  const _step = (v) => (v <= 0 ? 0 : v >= 1 ? 4096 : Math.round(v * 4096));

  function compositeItemDds(src, invX, invY, colors) {
    const fw = Math.max(1, invX) * 24;
    const fh = Math.max(1, invY) * 24;
    const frames = Math.min(16, Math.floor(src.w / fw));
    if (frames <= 0 || fh <= 0) return src;
    const out = { w: fw, h: Math.min(fh, src.h), px: new Uint8Array(fw * Math.min(fh, src.h) * 4) };
    const sp = src.px, op = out.px, rows = out.h;
    const lin = [];
    for (let k = 0; k < frames; k++) {
      for (let c = 0; c < 3; c++) {
        const slot = k < 3 ? colors[k][c] : k === 3 ? 0.5 : 0;
        const t = new Float32Array(256);
        for (let p = 0; p < 256; p++) t[p] = _LIN[_step(slot + p / 127.5 - 1)];
        lin.push(t);
      }
    }
    let any = false;
    for (let y = 0; y < rows; y++) {
      for (let x = 0; x < fw; x++) {
        let s0 = 0, s1 = 0, s2 = 0, alpha = 0;
        for (let k = 0; k < frames; k++) {
          const o = (y * src.w + k * fw + x) * 4, a = sp[o + 3];
          if (a === 0) continue;
          const af = a / 255;
          s0 += lin[k * 3][sp[o]] * af;
          s1 += lin[k * 3 + 1][sp[o + 1]] * af;
          s2 += lin[k * 3 + 2][sp[o + 2]] * af;
          alpha += af;
        }
        if (alpha >= 1 / 3) {
          const q = (y * fw + x) * 4;
          op[q] = _SRGB[_step(s0)]; op[q + 1] = _SRGB[_step(s1)]; op[q + 2] = _SRGB[_step(s2)]; op[q + 3] = 255;
          any = true;
        }
      }
    }
    return any ? out : src;
  }

  // gui_charmake_*.dds icons are 256x32 (hair/eye/mouth) or 256x64 (face) 4x64px strips:
  //   Frame 0 (0..63):    solid white background tile
  //   Frame 1 (64..127):  tinted fill layer (face = multiply skin; hair/eye = ADDSIGNED fill)
  //   Frame 2 (128..191): dark line-art / outline layer composited over Frame 1
  function compositeCharMakeDds(src, baseName) {
    if (src.w < 192 || (src.h !== 32 && src.h !== 64)) return src;
    const isFace = baseName.includes('_face_');
    const isEye = baseName.includes('_eye_');
    const isMouth = baseName.includes('_mouth_');
    const tint = isFace ? [242 / 255, 212 / 255, 192 / 255]
      : isEye ? [59 / 255, 115 / 255, 185 / 255]
      : isMouth ? [216 / 255, 124 / 255, 124 / 255]
      : [124 / 255, 86 / 255, 58 / 255]; // hair

    const fw = 44;
    const fh = Math.min(src.h, isFace ? 44 : 32);
    const tmp = new Uint8Array(fw * fh * 4);
    const sp = src.px;
    let minX = fw, maxX = -1, minY = fh, maxY = -1;

    for (let y = 0; y < fh; y++) {
      for (let x = 0; x < fw; x++) {
        const o1 = (y * src.w + (64 + x)) * 4;
        const o2 = (y * src.w + (128 + x)) * 4;
        const a1 = sp[o1 + 3] / 255;
        const a2 = sp[o2 + 3] / 255;
        if (a1 <= 0 && a2 <= 0) continue;

        let r = 0, g = 0, b = 0, a = 0;
        if (a1 > 0) {
          if (isFace) {
            r = tint[0] * (sp[o1] / 255);
            g = tint[1] * (sp[o1 + 1] / 255);
            b = tint[2] * (sp[o1 + 2] / 255);
          } else {
            r = Math.max(0, Math.min(1, tint[0] + sp[o1] / 127.5 - 1));
            g = Math.max(0, Math.min(1, tint[1] + sp[o1 + 1] / 127.5 - 1));
            b = Math.max(0, Math.min(1, tint[2] + sp[o1 + 2] / 127.5 - 1));
          }
          a = a1;
        }
        if (a2 > 0) {
          const r2 = sp[o2] / 255, g2 = sp[o2 + 1] / 255, b2 = sp[o2 + 2] / 255;
          const outA = a2 + a * (1 - a2);
          if (outA > 0) {
            r = (r2 * a2 + r * a * (1 - a2)) / outA;
            g = (g2 * a2 + g * a * (1 - a2)) / outA;
            b = (b2 * a2 + b * a * (1 - a2)) / outA;
            a = outA;
          }
        }
        if (a > 0.04) {
          const q = (y * fw + x) * 4;
          tmp[q] = Math.round(r * 255);
          tmp[q + 1] = Math.round(g * 255);
          tmp[q + 2] = Math.round(b * 255);
          tmp[q + 3] = Math.round(a * 255);
          if (x < minX) minX = x;
          if (x > maxX) maxX = x;
          if (y < minY) minY = y;
          if (y > maxY) maxY = y;
        }
      }
    }

    if (maxX < minX || maxY < minY) return src;

    // Crop to a centered square around the art (minimum 28px so small mouths stay proportional)
    const bw = maxX - minX + 1;
    const bh = maxY - minY + 1;
    const side = Math.max(28, Math.max(bw, bh) + 4);
    const out = { w: side, h: side, px: new Uint8Array(side * side * 4) };
    const offX = Math.floor((side - bw) / 2) - minX;
    const offY = Math.floor((side - bh) / 2) - minY;
    for (let y = minY; y <= maxY; y++) {
      const dy = y + offY;
      if (dy < 0 || dy >= side) continue;
      for (let x = minX; x <= maxX; x++) {
        const dx = x + offX;
        if (dx < 0 || dx >= side) continue;
        const so = (y * fw + x) * 4;
        const doff = (dy * side + dx) * 4;
        out.px[doff] = tmp[so];
        out.px[doff + 1] = tmp[so + 1];
        out.px[doff + 2] = tmp[so + 2];
        out.px[doff + 3] = tmp[so + 3];
      }
    }
    return out;
  }

  function itemFixedColorHex(itemRow, slotNum) {
    if (!itemRow || !itemRow.XML) return null;
    const m = new RegExp('\\bcol' + slotNum + '\\s*=\\s*(?:&quot;|")([0-9a-fA-F]{6,8})(?:&quot;|")', 'i').exec(itemRow.XML);
    return m ? S3D.hexColor(m[1]) : null;
  }

  function requestDdsIcon(ddsBaseName, imgEl, itemRow) {
    if (!ddsBaseName || !state.packs) return;
    const base = ddsBaseName.toLowerCase();
    const fxCols = itemRow ? [1, 2, 3].map((s) => itemFixedColorHex(itemRow, s) || itemRow['App_Color' + s] || '').join(',') : '';
    const cacheKey = itemRow
      ? ('item:' + base + ':' + (itemRow.Inv_XSize || 1) + 'x' + (itemRow.Inv_YSize || 1) + ':' + fxCols)
      : ('gui:' + base);
    if (state.iconUrlCache.has(cacheKey)) {
      const url = state.iconUrlCache.get(cacheKey);
      if (url) imgEl.src = url;
      return;
    }
    const path = (itemRow && state.packs.has('gfx/image/' + base + '.dds'))
      ? ('gfx/image/' + base + '.dds')
      : state.db.guiDds.get(base);
    if (!path) return;
    state.iconQueue.push({ key: cacheKey, base, path, imgEl, itemRow });
    queueMicrotask(pumpIconQueue);
  }

  function pumpIconQueue() {
    while (state.iconBusy < 6 && state.iconQueue.length) {
      const job = state.iconQueue.shift();
      if (!job.imgEl.isConnected) continue;
      if (state.iconUrlCache.has(job.key)) {
        const url = state.iconUrlCache.get(job.key);
        if (url) job.imgEl.src = url;
        continue;
      }
      state.iconBusy++;
      (async () => {
        try {
          const data = await state.packs.read(job.path);
          let img = data && (P().decodeImage ? P().decodeImage(data) : P().decodeDds(data));
          if (img && img.w > 0 && img.h > 0) {
            if (job.itemRow) {
              const dyes = await Promise.all([1, 2, 3].map((s) => S3D.dyeOf(state.packs, s, job.itemRow['App_Color' + s])));
              const cols = dyes.map((d, idx) => {
                const fixed = itemFixedColorHex(job.itemRow, idx + 1);
                return S3D.hexRgb(fixed || d.rgb || '#808080');
              });
              img = compositeItemDds(img, +(job.itemRow.Inv_XSize || 1), +(job.itemRow.Inv_YSize || 1), cols);
            } else if (job.base && job.base.startsWith('gui_charmake_')) {
              img = compositeCharMakeDds(img, job.base);
            }
            const c = document.createElement('canvas');
            c.width = img.w; c.height = img.h;
            const ctx = c.getContext('2d');
            const idata = ctx.createImageData(img.w, img.h);
            idata.data.set(img.px);
            ctx.putImageData(idata, 0, 0);
            const url = c.toDataURL('image/png');
            state.iconUrlCache.set(job.key, url);
            if (job.imgEl.isConnected) job.imgEl.src = url;
          } else {
            state.iconUrlCache.set(job.key, '');
          }
        } catch (e) {
          state.iconUrlCache.set(job.key, '');
        } finally {
          state.iconBusy--;
          pumpIconQueue();
        }
      })();
    }
  }

  // ======================================================================================
  // Character Building & 3D Sync
  // ======================================================================================

  function currentRaceMeta() {
    return RACES.find((r) => r.id === state.char.raceId) || RACES[0];
  }

  async function resolveItemDefaults(item) {
    const dyes = await Promise.all([1, 2, 3].map((slot) => S3D.dyeOf(state.packs, slot, item.row['App_Color' + slot])));
    return {
      defaults: dyes.map((d, idx) => {
        const fixed = itemFixedColorHex(item.row, idx + 1);
        return fixed || d.rgb || '#ffffff';
      }),
      presets: dyes.map((d) => d.presets || []),
    };
  }

  const RACE_PROFILES_STORAGE_KEY = 'mabiCharSim_raceProfiles_v1';

  function cloneSlotsMap(slots) {
    const out = {};
    for (const [k, v] of Object.entries(slots || {})) {
      if (!v || !v.id) continue;
      out[+k] = {
        id: +v.id,
        colors: Array.isArray(v.colors) ? v.colors.slice() : ['#ffffff', '#ffffff', '#ffffff'],
        defaults: Array.isArray(v.defaults) ? v.defaults.slice() : ['#ffffff', '#ffffff', '#ffffff'],
        presets: Array.isArray(v.presets) ? v.presets.map((p) => (Array.isArray(p) ? p.slice() : [])) : [[], [], []],
      };
    }
    return out;
  }

  function createDefaultRaceProfile(raceId) {
    const r = RACES.find((x) => x.id === raceId) || RACES[0];
    const facePool = (r.gender === 1 ? state.db.femaleFaces : state.db.maleFaces)
      .filter((f) => !f.allow || f.allow.includes('/' + r.raceTag + '/'));
    const hairPool = (r.gender === 1 ? state.db.femaleHairs : state.db.maleHairs)
      .filter((h) => !h.allow || h.allow.includes('/' + r.raceTag + '/'));
    const faceId = facePool.find((f) => f.id === r.defaultFace)?.id || facePool[0]?.id || r.defaultFace;
    const hairId = hairPool.find((h) => h.id === r.defaultHair)?.id || hairPool[0]?.id || r.defaultHair;

    const matchEmotions = (list) => {
      const matched = list.filter((e) => emotionMatchesFace(e, faceId));
      const generic = list.filter((e) => !e.faceIds);
      return matched.length ? matched : (generic.length ? generic : list);
    };
    const eyes = matchEmotions(state.db.eyes);
    const mouths = matchEmotions(state.db.mouths);

    const defSkin = state.db.skinColors.find((s) => s.id === 16) || state.db.skinColors[0];
    const defHairColor = state.db.hairColors.find((s) => s.id === 0) || state.db.hairColors[0];
    const defEyeColor = state.db.eyeColors.find((s) => s.id === 3) || state.db.eyeColors[0];

    return {
      age: 17,
      scales: { height: 1.0, fatness: 1.0, upper: 1.0, lower: 1.0 },
      skinColorId: defSkin ? defSkin.id : 16,
      skinHex: defSkin ? defSkin.hex : (state.db.palette.get(16) || '#f2d4c0'),
      faceId,
      hairId,
      hairColorId: defHairColor ? defHairColor.id : 0,
      hairHex: defHairColor ? defHairColor.hex : '#2f2822',
      eyeType: eyes.length ? eyes[0].id : 0,
      eyeColorId: defEyeColor ? defEyeColor.id : 3,
      eyeHex: defEyeColor ? defEyeColor.hex : (state.db.palette.get(3) || '#2c5b9e'),
      mouthType: mouths.length ? mouths[0].id : 0,
      activeWeaponSet: 0,
      hoodUp: false,
      spreadWings: true,
      slots: {},
    };
  }

  function cloneRaceProfile(p) {
    return {
      age: Number.isFinite(+p.age) ? +p.age : 17,
      scales: {
        height: Number.isFinite(+(p.scales && p.scales.height)) ? +p.scales.height : 1.0,
        fatness: Number.isFinite(+(p.scales && p.scales.fatness)) ? +p.scales.fatness : 1.0,
        upper: Number.isFinite(+(p.scales && p.scales.upper)) ? +p.scales.upper : 1.0,
        lower: Number.isFinite(+(p.scales && p.scales.lower)) ? +p.scales.lower : 1.0,
      },
      skinColorId: p.skinColorId ?? 16,
      skinHex: S3D.hexColor(p.skinHex) || '#f2d4c0',
      faceId: +p.faceId || 0,
      hairId: +p.hairId || 0,
      hairColorId: p.hairColorId ?? 0,
      hairHex: S3D.hexColor(p.hairHex) || '#2f2822',
      eyeType: +p.eyeType || 0,
      eyeColorId: p.eyeColorId ?? 3,
      eyeHex: S3D.hexColor(p.eyeHex) || '#2c5b9e',
      mouthType: +p.mouthType || 0,
      activeWeaponSet: p.activeWeaponSet === 1 ? 1 : 0,
      hoodUp: !!p.hoodUp,
      spreadWings: p.spreadWings !== false,
      slots: cloneSlotsMap(p.slots),
    };
  }

  function applyProfileToChar(profile) {
    state.char.age = profile.age;
    state.char.scales = {
      height: profile.scales.height,
      fatness: profile.scales.fatness,
      upper: profile.scales.upper,
      lower: profile.scales.lower,
    };
    state.char.skinColorId = profile.skinColorId;
    state.char.skinHex = profile.skinHex;
    state.char.faceId = profile.faceId;
    state.char.hairId = profile.hairId;
    state.char.hairColorId = profile.hairColorId;
    state.char.hairHex = profile.hairHex;
    state.char.eyeType = profile.eyeType;
    state.char.eyeColorId = profile.eyeColorId;
    state.char.eyeHex = profile.eyeHex;
    state.char.mouthType = profile.mouthType;
    state.char.activeWeaponSet = profile.activeWeaponSet === 1 ? 1 : 0;
    state.char.hoodUp = !!profile.hoodUp;
    state.char.spreadWings = profile.spreadWings !== false;
    state.char.slots = cloneSlotsMap(profile.slots);
    syncWeaponSlotSelectionToActiveSet();
    if ($('inAge')) $('inAge').value = String(state.char.age);
    if ($('chkHoodUp')) $('chkHoodUp').checked = state.char.hoodUp;
    if ($('chkSpreadWings')) $('chkSpreadWings').checked = state.char.spreadWings;
    updateWeaponSetToggleUI();
  }

  function readStoredRaceProfiles() {
    try {
      const raw = localStorage.getItem(RACE_PROFILES_STORAGE_KEY);
      if (!raw) return {};
      const parsed = JSON.parse(raw);
      return (parsed && typeof parsed === 'object') ? parsed : {};
    } catch {
      return {};
    }
  }

  function saveRaceProfile(raceId, source) {
    if (!raceId || !source) return;
    const cloned = cloneRaceProfile(source);
    state.raceProfiles[raceId] = cloned;
    try {
      const stored = readStoredRaceProfiles();
      const compactSlots = {};
      for (const [k, v] of Object.entries(cloned.slots || {})) {
        if (v && v.id) compactSlots[String(k)] = { id: +v.id, colors: (v.colors || []).slice(0, 3) };
      }
      stored[String(raceId)] = {
        age: cloned.age,
        scales: cloned.scales,
        skinColorId: cloned.skinColorId,
        skinHex: cloned.skinHex,
        faceId: cloned.faceId,
        hairId: cloned.hairId,
        hairColorId: cloned.hairColorId,
        hairHex: cloned.hairHex,
        eyeType: cloned.eyeType,
        eyeColorId: cloned.eyeColorId,
        eyeHex: cloned.eyeHex,
        mouthType: cloned.mouthType,
        activeWeaponSet: cloned.activeWeaponSet,
        hoodUp: cloned.hoodUp,
        spreadWings: cloned.spreadWings,
        slots: compactSlots,
      };
      localStorage.setItem(RACE_PROFILES_STORAGE_KEY, JSON.stringify(stored));
    } catch {}
  }

  function saveCurrentRaceProfile() {
    saveRaceProfile(state.char.raceId, state.char);
  }

  async function restoreRaceProfile(raceId) {
    if (!raceId) return null;
    if (Object.prototype.hasOwnProperty.call(state.raceProfiles, raceId)) {
      return cloneRaceProfile(state.raceProfiles[raceId]);
    }
    const stored = readStoredRaceProfiles()[String(raceId)];
    if (!stored || typeof stored !== 'object') return null;
    const base = createDefaultRaceProfile(raceId);
    const hydratedSlots = {};
    for (const [pStr, s] of Object.entries(stored.slots || {})) {
      if (!s || !s.id) continue;
      const item = state.db.itemsById.get(+s.id);
      if (!item) continue;
      const { defaults, presets } = await resolveItemDefaults(item);
      const colors = [0, 1, 2].map((i) => S3D.hexColor(s.colors && s.colors[i]) || defaults[i]);
      hydratedSlots[+pStr] = { id: item.id, colors, defaults, presets };
    }
    const profile = {
      age: Number.isFinite(+stored.age) && +stored.age >= 10 && +stored.age <= 25 ? +stored.age : base.age,
      scales: {
        height: Number.isFinite(+(stored.scales && stored.scales.height)) ? +stored.scales.height : base.scales.height,
        fatness: Number.isFinite(+(stored.scales && stored.scales.fatness)) ? +stored.scales.fatness : base.scales.fatness,
        upper: Number.isFinite(+(stored.scales && stored.scales.upper)) ? +stored.scales.upper : base.scales.upper,
        lower: Number.isFinite(+(stored.scales && stored.scales.lower)) ? +stored.scales.lower : base.scales.lower,
      },
      skinColorId: stored.skinColorId ?? base.skinColorId,
      skinHex: S3D.hexColor(stored.skinHex) || base.skinHex,
      faceId: +stored.faceId || base.faceId,
      hairId: +stored.hairId || base.hairId,
      hairColorId: stored.hairColorId ?? base.hairColorId,
      hairHex: S3D.hexColor(stored.hairHex) || base.hairHex,
      eyeType: Number.isFinite(+stored.eyeType) ? +stored.eyeType : base.eyeType,
      eyeColorId: stored.eyeColorId ?? base.eyeColorId,
      eyeHex: S3D.hexColor(stored.eyeHex) || base.eyeHex,
      mouthType: Number.isFinite(+stored.mouthType) ? +stored.mouthType : base.mouthType,
      activeWeaponSet: stored.activeWeaponSet === 1 ? 1 : 0,
      hoodUp: !!stored.hoodUp,
      spreadWings: stored.spreadWings !== false,
      slots: hydratedSlots,
    };
    state.raceProfiles[raceId] = cloneRaceProfile(profile);
    return profile;
  }

  async function equipItemInPocket(pocket, itemId, overrideColors) {
    if (!itemId) {
      delete state.char.slots[pocket];
      saveCurrentRaceProfile();
      updateWeaponSetToggleUI();
      renderEquipRack();
      renderDyePanel();
      renderItemBrowser();
      rebuildAnimationList(true, true);
      await scheduleRebuild(true);
      return;
    }
    const item = state.db.itemsById.get(+itemId);
    if (!item) return;
    const { defaults, presets } = await resolveItemDefaults(item);
    const colors = [0, 1, 2].map((i) => S3D.hexColor(overrideColors && overrideColors[i]) || defaults[i]);
    state.char.slots[pocket] = { id: item.id, colors, defaults, presets };
    state.selectedPocket = pocket;
    if (isWeaponPocket(pocket)) enforceWeaponHandedness(pocket);
    saveCurrentRaceProfile();
    updateWeaponSetToggleUI();
    renderEquipRack();
    renderItemBrowser();
    // Auto-switch to item's special idle motion or weapon stance atomically with the 3D rebuild
    rebuildAnimationList(true, true);
    await scheduleRebuild(true);
    renderDyePanel();
  }

  async function scheduleRebuild(keepCamera) {
    if (state.rebuildPending) {
      state.rebuildQueued = true;
      return;
    }
    state.rebuildPending = true;
    try {
      await rebuildCharacter3D(keepCamera);
    } finally {
      state.rebuildPending = false;
      if (state.rebuildQueued) {
        state.rebuildQueued = false;
        scheduleRebuild(true);
      }
    }
  }

  async function rebuildCharacter3D(keepCamera) {
    if (!state.viewport) return;
    const raceRow = state.db.races.get(state.char.raceId);
    if (!raceRow) return;

    const items = [];
    // Face (pocket 3)
    const faceItem = state.db.itemsById.get(state.char.faceId);
    if (faceItem) items.push({ pocket: 3, row: faceItem.row, colors: [state.char.skinHex, state.char.skinHex, state.char.skinHex] });
    // Hair (pocket 4)
    const hairItem = state.db.itemsById.get(state.char.hairId);
    if (hairItem) items.push({ pocket: 4, row: hairItem.row, colors: [state.char.hairHex, state.char.hairHex, state.char.hairHex] });
    // Equipped slots (all pockets including both active & inactive/sheathed weapon sets in Pleione attach order)
    for (const pocket of [8, 5, 6, 7, 9, 10, 11, 12, 13, 48, 90]) {
      const eq = state.char.slots[pocket];
      if (!eq) continue;
      const item = state.db.itemsById.get(eq.id);
      if (item) items.push({ pocket, row: item.row, colors: eq.colors });
    }

    const eyeEntry = resolveEmotion(state.db.eyes, state.char.eyeType, state.char.faceId);
    const mouthEntry = resolveEmotion(state.db.mouths, state.char.mouthType, state.char.faceId);

    // Resolve the target animation path BEFORE loading the character so the new skeleton and
    // its matching animation swap in atomically on the exact same frame (no crumpled flash!).
    let aniPath = state.currentAnimPath;
    if (!aniPath) {
      const stand = state.availableAnims.find((a) => a.isItemIdle) || state.availableAnims.find((a) => a.key === 'StandFriendly01');
      if (stand) {
        aniPath = stand.path;
        state.currentAnimPath = stand.path;
        state.currentAnimLabel = stand.label;
        $('currentAnimLabel').textContent = 'Pose: ' + stand.label;
      }
    }

    await state.viewport.loadCharacter({
      raceRow,
      items,
      skin: state.char.skinHex,
      hair: state.char.hairHex,
      eye: state.char.eyeHex,
      eyeTexIdx: eyeEntry ? eyeEntry.texIdx : 0,
      mouthTexIdx: mouthEntry ? mouthEntry.texIdx : 0,
      scales: state.char.scales,
      allowCrossRace: !state.enforceRestrictions,
      hoodUp: state.char.hoodUp,
      spreadWings: state.char.spreadWings,
      activeWeaponSet: state.char.activeWeaponSet === 1 ? 1 : 0,
      aniPath,
      aniPlaying: state.viewport.aniPlaying || !state.viewport.ani,
    }, keepCamera);

    renderDyePanel();
    updateCharBadge();
  }

  function updateCharBadge() {
    const r = currentRaceMeta();
    $('charBadge').textContent = (state.char.name || 'Character') + ' · ' + r.label;
  }

  // ======================================================================================
  // Motion / Gesture Resolver
  // ======================================================================================

  function findBestMotionClass(raceDesc, rightAnim, leftAnim) {
    const [kind, gender] = (raceDesc || '').toLowerCase().split('/');
    const seg = (c, v) => (c === v ? 2 : c === '*' ? 1 : 0);
    const best = (r, l) => {
      let found = null, score = 0;
      for (const [cls, m] of state.db.motionClasses) {
        const c = m.classifier;
        if (c[0] !== kind) continue;
        const s = [
          seg(c[1], gender || 'none') || (c[1] === 'none' || !gender ? 1 : 0),
          seg(c[2], r),
          seg(c[3], l),
        ];
        if (s.includes(0)) continue;
        const total = s[0] + s[1] * 4 + s[2] * 4;
        if (total > score) { score = total; found = cls; }
      }
      return found;
    };
    return best(rightAnim, leftAnim) || best(rightAnim, 'none') || best('none', 'none');
  }

  function collectMotionProps(cls) {
    // Walk parent chain: child overrides parent
    const map = new Map();
    const chain = [];
    let cur = cls;
    for (let i = 0; cur && i < 24; i++) {
      const m = state.db.motionClasses.get(cur);
      if (!m) break;
      chain.push(m);
      cur = m.parent;
    }
    for (let i = chain.length - 1; i >= 0; i--) {
      for (const p of chain[i].props) {
        map.set(p.cat + ':' + p.elem, p);
      }
    }
    return map;
  }

  function prettyAnimName(elem) {
    let s = elem.replace(/^motion/i, '').replace(/([a-z])([A-Z])/g, '$1 $2').replace(/_/g, ' ').trim();
    return s ? s[0].toUpperCase() + s.slice(1) : elem;
  }

  function normalizeAniPackPath(rawPath) {
    if (!rawPath) return null;
    let p = rawPath.trim().toLowerCase().replace(/\\/g, '/').replace(/^data\//, '');
    if (!p.endsWith('.ani')) p += '.ani';
    return state.packs && state.packs.has(p) ? p : null;
  }

  function collectEquippedItemMotions() {
    const r = currentRaceMeta();
    const isGiant = r.raceTag === 'giant';
    const isFemale = r.gender === 1;
    const idleKeys = isGiant
      ? (isFemale
        ? ['female_giant_custom_idle_motion', 'giant_custom_idle_motion', 'female_custom_idle_motion', 'custom_idle_motion']
        : ['giant_custom_idle_motion', 'custom_idle_motion'])
      : (isFemale
        ? ['female_custom_idle_motion', 'custom_idle_motion']
        : ['custom_idle_motion']);
    const addPrefix = isGiant ? 'giant_custom_idle_add_motion' : 'custom_idle_add_motion';

    // Prefer clothes / robe / active weapon set / head order for default custom idle
    const ws = activeWeaponPockets();
    const order = [5, 9, ws.r, ws.l, 8, 6, 7, 48, 90];
    const out = [];
    const seen = new Set();
    for (const pocket of order) {
      const eq = state.char.slots[pocket];
      if (!eq) continue;
      const item = state.db.itemsById.get(eq.id);
      if (!item || !item.xmlAttrs) continue;
      const xa = item.xmlAttrs;
      for (const k of idleKeys) {
        const p = normalizeAniPackPath(xa[k]);
        if (p && !seen.has(p)) {
          seen.add(p);
          out.push({ key: 'item_idle_' + item.id, label: item.name + ' (Idle)', cat: 'standard', tag: 'Item', path: p, isItemIdle: true });
          break;
        }
      }
      for (let i = 1; i <= 4; i++) {
        const p = normalizeAniPackPath(xa[addPrefix + i] || xa['custom_idle_add_motion' + i]);
        if (p && !seen.has(p)) {
          seen.add(p);
          out.push({ key: 'item_add_' + item.id + '_' + i, label: item.name + ' (Motion ' + i + ')', cat: 'standard', tag: 'Item', path: p });
        }
      }
    }
    return out;
  }

  function rebuildAnimationList(autoUpdateStand, deferApply) {
    const raceRow = state.db.races.get(state.char.raceId);
    if (!raceRow) return;
    const ws = activeWeaponPockets();
    const rSlot = state.char.slots[ws.r], lSlot = state.char.slots[ws.l];
    const rItem = rSlot && state.db.itemsById.get(rSlot.id);
    const lItem = lSlot && state.db.itemsById.get(lSlot.id);
    const toolAnim = (it) => ((/^\s*([a-z0-9_]+)/i.exec((it && it.row.App_AnimationType) || '') || [])[1] || 'none').toLowerCase();

    const cls = findBestMotionClass(raceRow.RaceDesc || '', toolAnim(rItem), toolAnim(lItem));
    const props = collectMotionProps(cls);
    const list = [{ key: '__bind__', label: 'Bind Pose (T-Pose)', cat: 'standard', tag: 'Static', path: null }];
    const seenPaths = new Set();

    // Equipped item custom idle / special motions appear first!
    const itemMotions = collectEquippedItemMotions();
    for (const im of itemMotions) {
      seenPaths.add(im.path);
      list.push(im);
    }

    const addProp = (catName, elemName, label, uiCat, tag) => {
      const p = props.get(catName + ':' + elemName);
      if (!p || !p.val) return;
      const path = 'gfx/char/' + p.val.toLowerCase().replace(/\\/g, '/') + '.ani';
      if (!state.packs.has(path) || seenPaths.has(path)) return;
      seenPaths.add(path);
      list.push({ key: elemName, label, cat: uiCat, tag, path });
    };

    // Standard & Stances first
    addProp('Stand', 'StandFriendly01', 'Standing (Idle)', 'standard', 'Stand');
    addProp('Stand', 'StandOffensive01', 'Battle Stance', 'standard', 'Battle');
    addProp('Stand', 'StandFriendly02', 'Standing Alt 1', 'standard', 'Stand');
    addProp('Stand', 'StandFriendly03', 'Standing Alt 2', 'standard', 'Stand');
    addProp('Walk', 'WalkFriendly', 'Walk', 'standard', 'Move');
    addProp('Run', 'RunFriendly', 'Run', 'standard', 'Move');
    addProp('Walk', 'WalkOffensive', 'Battle Walk', 'standard', 'Move');
    addProp('Run', 'RunOffensive', 'Battle Run', 'standard', 'Move');
    addProp('Sit', 'Sit01', 'Sit Down', 'standard', 'Sit');
    addProp('Sit', 'Sit02', 'Sit Alt 1', 'standard', 'Sit');
    addProp('Sit', 'Sit03', 'Sit Alt 2', 'standard', 'Sit');
    addProp('Sit', 'SitKing', 'Royal Sit', 'standard', 'Sit');

    // Gestures (mcSocialMotion)
    const gestures = [];
    for (const p of props.values()) {
      if (p.cat !== 'mcSocialMotion' || !p.val) continue;
      const path = 'gfx/char/' + p.val.toLowerCase().replace(/\\/g, '/') + '.ani';
      if (!state.packs.has(path) || seenPaths.has(path)) continue;
      seenPaths.add(path);
      const shortKey = p.elem.replace(/^motion/i, '').toLowerCase();
      const desc = state.db.socialDesc.get(shortKey);
      const label = desc ? (desc.label[0].toUpperCase() + desc.label.slice(1)) : prettyAnimName(p.elem);
      gestures.push({ key: p.elem, label, cat: 'gestures', tag: 'Gesture', path });
    }
    gestures.sort((a, b) => a.label.localeCompare(b.label));
    list.push(...gestures);

    // Combat & Skills
    const COMBAT_CATS = new Set(['Attack', 'Combat', 'MagicCasting', 'MagicElemental', 'MagicEtc', 'Alchemy', 'Bard', 'DemiGod', 'Knight', 'Magician', 'Emotion', 'UseItem', 'fashionShow']);
    const combat = [];
    for (const p of props.values()) {
      if (!COMBAT_CATS.has(p.cat) || !p.val) continue;
      const path = 'gfx/char/' + p.val.toLowerCase().replace(/\\/g, '/') + '.ani';
      if (!state.packs.has(path) || seenPaths.has(path)) continue;
      seenPaths.add(path);
      combat.push({ key: p.elem, label: prettyAnimName(p.elem), cat: 'combat', tag: p.cat, path });
    }
    combat.sort((a, b) => a.tag.localeCompare(b.tag) || a.label.localeCompare(b.label));
    list.push(...combat);

    state.availableAnims = list;
    renderAnimList();

    if (autoUpdateStand) {
      // Pick equipped item's custom idle motion first (if any), else weapon/default StandFriendly01
      const preferred = itemMotions.find((x) => x.isItemIdle) || list.find((a) => a.key === 'StandFriendly01');
      if (preferred && (state.currentAnimAuto || !state.currentAnimPath)) {
        state.currentAnimPath = preferred.path;
        state.currentAnimLabel = preferred.label;
        $('currentAnimLabel').textContent = 'Pose: ' + preferred.label;
        if (!deferApply && state.viewport && state.viewport.model) {
          selectAnimation(preferred, true);
        } else {
          renderAnimList();
        }
      }
    }
  }

  async function selectAnimation(anim, isAuto) {
    state.currentAnimPath = anim.path;
    state.currentAnimLabel = anim.label;
    state.currentAnimAuto = !!isAuto;
    $('currentAnimLabel').textContent = 'Pose: ' + anim.label;
    const res = await state.viewport.setAnimation(anim.path, true);
    $('btnPlayPause').textContent = (res.duration > 0 && state.viewport.aniPlaying) ? 'Pause' : 'Play';
    renderAnimList();
  }

  // ======================================================================================
  // UI Rendering
  // ======================================================================================

  function renderRaceGrid() {
    const grid = $('raceGrid');
    grid.innerHTML = '';
    for (const r of RACES) {
      const b = document.createElement('button');
      b.type = 'button';
      b.className = 'race-btn' + (r.id === state.char.raceId ? ' active' : '');
      b.textContent = r.label;
      b.onclick = () => switchRace(r.id);
      grid.appendChild(b);
    }
  }

  async function switchRace(newRaceId, restoreSavedProfile = true) {
    const prevRaceId = state.char.raceId;
    const r = RACES.find((x) => x.id === newRaceId) || RACES[0];
    if (prevRaceId && prevRaceId !== r.id) {
      saveRaceProfile(prevRaceId, state.char);
    }
    state.char.raceId = r.id;

    // Never carry selections (appearance, colors, scales, or equips) over from another gender/race.
    // Either restore this race's own previously saved profile, or load fresh race-specific defaults.
    if (!restoreSavedProfile) {
      applyProfileToChar(createDefaultRaceProfile(r.id));
    } else if (prevRaceId !== r.id) {
      const saved = await restoreRaceProfile(r.id);
      applyProfileToChar(saved || createDefaultRaceProfile(r.id));
      enforceWeaponHandedness(10);
      enforceWeaponHandedness(11);
    } else {
      enforceWeaponHandedness(10);
      enforceWeaponHandedness(11);
    }

    // Ensure restored styles still match current restriction mode
    const faces = filteredFaces();
    if (faces.length && !faces.some((f) => f.id === state.char.faceId)) {
      state.char.faceId = faces.find((f) => f.id === r.defaultFace)?.id || faces[0]?.id || r.defaultFace;
    }
    const hairs = filteredHairs();
    if (hairs.length && !hairs.some((h) => h.id === state.char.hairId)) {
      state.char.hairId = hairs.find((h) => h.id === r.defaultHair)?.id || hairs[0]?.id || r.defaultHair;
    }
    const eyes = filteredEyes();
    if (eyes.length && !eyes.some((e) => e.id === state.char.eyeType)) {
      state.char.eyeType = eyes[0].id;
    }
    const mouths = filteredMouths();
    if (mouths.length && !mouths.some((m) => m.id === state.char.mouthType)) {
      state.char.mouthType = mouths[0].id;
    }

    if (prevRaceId !== r.id) {
      if (/^New (?:Human|Elf|Giant) [FM]$/.test(state.char.name || '')) {
        state.char.name = 'New ' + r.label;
      }
      for (const id of ['hairSearch', 'faceSearch', 'eyeSearch', 'mouthSearch', 'itemSearch']) {
        if ($(id)) $(id).value = '';
      }
      state.browserPage = 1;
    }

    state.currentAnimPath = null;
    state.currentAnimAuto = true;
    renderRaceGrid();
    updateCharBadge();
    renderAppearancePickers();
    renderSlotFilterBar();
    renderEquipRack();
    renderDyePanel();
    renderItemBrowser();
    rebuildAnimationList(false);
    await scheduleRebuild(false);
  }

  function styleAllowedForRace(style, raceTag) {
    if (!state.enforceRestrictions || !style.allow) return true;
    return style.allow.includes('/' + raceTag + '/');
  }

  function filteredHairs() {
    const r = currentRaceMeta();
    const base = state.enforceRestrictions
      ? (r.gender === 1 ? state.db.femaleHairs : state.db.maleHairs)
      : [...state.db.femaleHairs, ...state.db.maleHairs];
    const seen = new Set();
    return base.filter((h) => {
      if (seen.has(h.id)) return false;
      if (!styleAllowedForRace(h, r.raceTag)) return false;
      seen.add(h.id);
      return true;
    });
  }

  function filteredFaces() {
    const r = currentRaceMeta();
    const base = state.enforceRestrictions
      ? (r.gender === 1 ? state.db.femaleFaces : state.db.maleFaces)
      : [...state.db.femaleFaces, ...state.db.maleFaces];
    const seen = new Set();
    return base.filter((f) => {
      if (seen.has(f.id)) return false;
      if (!styleAllowedForRace(f, r.raceTag)) return false;
      seen.add(f.id);
      return true;
    });
  }

  function emotionMatchesFace(entry, faceId) {
    if (!entry.faceIds) return false;
    if (entry.faceIds.has(faceId)) return true;
    // Giant Male faces (8901..8905, 8911..8915) share the Giant Male 8900 UV layout
    if (faceId >= 8900 && faceId < 9000 && entry.faceIds.has(8900)) return true;
    // Giant Female faces (7900..7999 except 7905 which has its own entries) share 7900 UV layout
    if (faceId >= 7900 && faceId < 8000 && faceId !== 7905 && entry.faceIds.has(7900)) return true;
    return false;
  }

  function resolveEmotion(list, emotionId, faceId) {
    let exact = null, generic = null, any = null;
    for (const e of list) {
      if (e.id !== emotionId) continue;
      if (!any) any = e;
      if (emotionMatchesFace(e, faceId)) { exact = e; break; }
      if (!e.faceIds && !generic) generic = e;
    }
    return exact || generic || any || list[0];
  }

  function filteredEmotions(list) {
    const faceId = state.char.faceId;
    const matched = list.filter((e) => emotionMatchesFace(e, faceId));
    const generic = list.filter((e) => !e.faceIds);
    const pool = state.enforceRestrictions
      ? (matched.length ? matched : generic)
      : [...matched, ...generic, ...list];
    const seen = new Set();
    const out = [];
    for (const e of pool) {
      if (seen.has(e.id)) continue;
      seen.add(e.id);
      out.push(e);
    }
    return out;
  }

  function filteredEyes() { return filteredEmotions(state.db.eyes); }
  function filteredMouths() { return filteredEmotions(state.db.mouths); }

  function renderSwatches(container, list, activeHex, onPick) {
    container.innerHTML = '';
    for (const s of list) {
      const b = document.createElement('button');
      b.type = 'button';
      b.className = 'swatch' + (s.hex.toLowerCase() === (activeHex || '').toLowerCase() ? ' active' : '');
      b.style.background = s.hex;
      b.title = s.name + ' (' + s.hex.toUpperCase() + ', ID ' + s.id + ')';
      b.onclick = () => onPick(s);
      container.appendChild(b);
    }
  }

  function renderStyleGrid(container, list, query, activeId, onPick) {
    const q = (query || '').trim().toLowerCase();
    const filtered = q ? list.filter((x) => x.name.toLowerCase().includes(q) || String(x.id).includes(q)) : list;
    container.innerHTML = '';
    const cap = Math.min(filtered.length, 160);
    for (let i = 0; i < cap; i++) {
      const st = filtered[i];
      const card = document.createElement('button');
      card.type = 'button';
      card.className = 'style-card' + (st.id === activeId ? ' active' : '');
      card.title = st.name + ' (ID ' + st.id + ')';

      const thumb = document.createElement('div');
      thumb.className = 'style-thumb';
      let img = null;
      if (st.icon && state.db.guiDds.has(st.icon)) {
        img = document.createElement('img');
        img.alt = '';
        thumb.appendChild(img);
      } else {
        thumb.textContent = '#' + st.id;
      }

      const nameEl = document.createElement('div');
      nameEl.className = 'style-name';
      nameEl.textContent = st.name;

      card.append(thumb, nameEl);
      card.onclick = () => onPick(st);
      container.appendChild(card);
      if (img) requestDdsIcon(st.icon, img);
    }
    if (!filtered.length) {
      container.innerHTML = '<div class="muted-note" style="grid-column:1/-1;padding:6px">No matching styles.</div>';
    }
  }

  function renderAppearancePickers() {
    // Skin swatches
    $('skinColorPicker').value = state.char.skinHex;
    $('skinColorHex').value = state.char.skinHex.toUpperCase();
    renderSwatches($('skinSwatches'), state.db.skinColors, state.char.skinHex, (s) => {
      state.char.skinColorId = s.id;
      state.char.skinHex = s.hex;
      $('skinColorPicker').value = s.hex;
      $('skinColorHex').value = s.hex.toUpperCase();
      saveCurrentRaceProfile();
      if (state.viewport) state.viewport.setColors({ skin: s.hex });
      renderAppearancePickers();
    });

    // Hair color swatches
    $('hairColorPicker').value = state.char.hairHex;
    $('hairColorHex').value = state.char.hairHex.toUpperCase();
    renderSwatches($('hairColorSwatches'), state.db.hairColors, state.char.hairHex, (s) => {
      state.char.hairColorId = s.id;
      state.char.hairHex = s.hex;
      $('hairColorPicker').value = s.hex;
      $('hairColorHex').value = s.hex.toUpperCase();
      saveCurrentRaceProfile();
      if (state.viewport) state.viewport.setColors({ hair: s.hex });
      renderAppearancePickers();
    });

    // Eye color swatches
    $('eyeColorPicker').value = state.char.eyeHex;
    $('eyeColorHex').value = state.char.eyeHex.toUpperCase();
    renderSwatches($('eyeColorSwatches'), state.db.eyeColors, state.char.eyeHex, (s) => {
      state.char.eyeColorId = s.id;
      state.char.eyeHex = s.hex;
      $('eyeColorPicker').value = s.hex;
      $('eyeColorHex').value = s.hex.toUpperCase();
      saveCurrentRaceProfile();
      if (state.viewport) state.viewport.setColors({ eye: s.hex });
      renderAppearancePickers();
    });

    // Age + Sliders + Editable Numeric Inputs
    if ($('inAge')) $('inAge').value = String(state.char.age || 17);
    $('slHeight').value = state.char.scales.height;
    $('valHeight').value = state.char.scales.height.toFixed(2);
    $('slFatness').value = state.char.scales.fatness;
    $('valFatness').value = state.char.scales.fatness.toFixed(2);
    $('slUpper').value = state.char.scales.upper;
    $('valUpper').value = state.char.scales.upper.toFixed(2);
    $('slLower').value = state.char.scales.lower;
    $('valLower').value = state.char.scales.lower.toFixed(2);

    // Style grids
    renderStyleGrid($('hairList'), filteredHairs(), $('hairSearch').value, state.char.hairId, async (st) => {
      state.char.hairId = st.id;
      saveCurrentRaceProfile();
      renderStyleGrid($('hairList'), filteredHairs(), $('hairSearch').value, state.char.hairId, () => {});
      renderAppearancePickers();
      await scheduleRebuild(true);
    });
    renderStyleGrid($('faceList'), filteredFaces(), $('faceSearch').value, state.char.faceId, async (st) => {
      state.char.faceId = st.id;
      saveCurrentRaceProfile();
      renderAppearancePickers();
      await scheduleRebuild(true);
    });
    renderStyleGrid($('eyeList'), filteredEyes(), $('eyeSearch').value, state.char.eyeType, async (st) => {
      state.char.eyeType = st.id;
      saveCurrentRaceProfile();
      renderAppearancePickers();
      if (state.viewport) {
        const mouth = resolveEmotion(state.db.mouths, state.char.mouthType, state.char.faceId);
        await state.viewport.setFaceTextures(st.texIdx, mouth ? mouth.texIdx : 0);
      }
    });
    renderStyleGrid($('mouthList'), filteredMouths(), $('mouthSearch').value, state.char.mouthType, async (st) => {
      state.char.mouthType = st.id;
      saveCurrentRaceProfile();
      renderAppearancePickers();
      if (state.viewport) {
        const eye = resolveEmotion(state.db.eyes, state.char.eyeType, state.char.faceId);
        await state.viewport.setFaceTextures(eye ? eye.texIdx : 0, st.texIdx);
      }
    });
  }

  function renderEquipRack() {
    updateWeaponSetToggleUI();
    const rack = $('equipRack');
    rack.innerHTML = '';
    const raceTag = currentRaceMeta().raceTag;
    const ws = activeWeaponPockets();
    const rSlot = state.char.slots[ws.r];
    const rItem = rSlot && state.db.itemsById.get(rSlot.id);
    const rMode = (state.enforceRestrictions && rItem) ? rightHandMode(rItem, raceTag) : 'one_hand';

    for (const sl of activeEquipSlots()) {
      const eq = state.char.slots[sl.pocket];
      const item = eq && state.db.itemsById.get(eq.id);
      const row = document.createElement('div');
      row.className = 'equip-row' + (state.selectedPocket === sl.pocket ? ' selected' : '');

      const slotName = document.createElement('div');
      slotName.className = 'equip-slot-name';
      slotName.textContent = sl.label;

      const info = document.createElement('div');
      info.className = 'equip-item-info';
      const nm = document.createElement('div');
      nm.className = 'equip-item-name' + (item ? '' : ' empty');
      if (item) {
        nm.textContent = item.name;
      } else if (sl.pocket === ws.l && rMode === 'two_hand') {
        nm.textContent = 'Occupied (2-Hand)';
      } else if (sl.pocket === ws.l && rMode === 'giant_1h_shield') {
        nm.textContent = 'Empty (Shield OK)';
      } else if (sl.pocket === ws.l && rMode === 'bow') {
        nm.textContent = 'Empty (Arrows/Bolts)';
      } else {
        nm.textContent = 'Empty';
      }
      info.appendChild(nm);
      if (item) {
        const sub = document.createElement('div');
        sub.className = 'equip-item-sub';
        sub.textContent = 'ID ' + item.id;
        info.appendChild(sub);
      }

      const dyes = document.createElement('div');
      dyes.className = 'equip-dyes';
      if (eq) {
        for (let i = 0; i < 3; i++) {
          const d = document.createElement('span');
          d.className = 'mini-dye';
          d.style.background = eq.colors[i] || '#ffffff';
          d.title = 'Part ' + String.fromCharCode(65 + i) + ': ' + (eq.colors[i] || '#ffffff').toUpperCase();
          dyes.appendChild(d);
        }
      }

      const clr = document.createElement('button');
      clr.type = 'button';
      clr.className = 'equip-clear';
      clr.textContent = eq ? '×' : '';
      clr.title = 'Unequip ' + sl.label;
      clr.style.visibility = eq ? 'visible' : 'hidden';
      clr.onclick = (e) => { e.stopPropagation(); equipItemInPocket(sl.pocket, null); };

      row.append(slotName, info, dyes, clr);
      row.onclick = () => {
        state.selectedPocket = sl.pocket;
        state.browserSlotFilter = String(sl.pocket);
        state.browserPage = 1;
        renderEquipRack();
        renderDyePanel();
        renderSlotFilterBar();
        renderItemBrowser();
      };
      rack.appendChild(row);
    }
  }

  function renderDyePanel() {
    const panel = $('dyePanel');
    const title = $('dyeCardTitle');
    const sl = slotMetaForPocket(state.selectedPocket);
    const eq = state.char.slots[state.selectedPocket];
    const item = eq && state.db.itemsById.get(eq.id);

    if (!sl || !eq || !item) {
      title.textContent = sl ? (sl.label + ' — Dyes') : 'Slot Dyes';
      panel.innerHTML = '<div class="muted-note">Equip an item in ' + (sl ? sl.label : 'a slot') + ' to customize its Part A / B / C dyes.</div>';
      return;
    }

    title.textContent = item.name + ' — Dyes';
    panel.innerHTML = '';

    // Determine dyeable slots directly from the loaded 3D mesh colormaps (exact MabiWiki behavior!)
    const usedMap = state.viewport && state.viewport.model && state.viewport.model.slotUsedDyes[sl.pocket];
    const slotNums = usedMap && usedMap.size ? [...usedMap.keys()].sort((a, b) => a - b) : [1, 2, 3];

    for (const num of slotNums) {
      const idx = num - 1;
      const partName = 'Part ' + String.fromCharCode(65 + idx);
      const bones = usedMap && usedMap.get(num) ? [...usedMap.get(num)].slice(0, 5).join(', ') : '';
      const curHex = eq.colors[idx] || '#ffffff';

      const wrap = document.createElement('div');
      wrap.className = 'dye-part';

      const head = document.createElement('div');
      head.className = 'dye-part-head';

      const left = document.createElement('div');
      const lbl = document.createElement('span');
      lbl.className = 'dye-part-label';
      lbl.textContent = partName;
      left.appendChild(lbl);
      if (bones) {
        const bEl = document.createElement('div');
        bEl.className = 'dye-part-bones';
        bEl.title = 'Mesh parts: ' + bones;
        bEl.textContent = bones;
        left.appendChild(bEl);
      }

      const right = document.createElement('div');
      right.className = 'inline-hex';
      const picker = document.createElement('input');
      picker.type = 'color';
      picker.value = curHex;
      const hexIn = document.createElement('input');
      hexIn.type = 'text';
      hexIn.className = 'hex-input';
      hexIn.maxLength = 7;
      hexIn.value = curHex.toUpperCase();

      const applyDye = (hex) => {
        const clean = S3D.hexColor(hex);
        if (!clean) return;
        eq.colors[idx] = clean;
        picker.value = clean;
        hexIn.value = clean.toUpperCase();
        saveCurrentRaceProfile();
        if (state.viewport) {
          state.viewport.setColors({ slotColors: { [sl.pocket]: eq.colors } });
        }
        renderEquipRack();
      };

      picker.oninput = () => applyDye(picker.value);
      hexIn.onchange = () => applyDye(hexIn.value);
      right.append(picker, hexIn);
      head.append(left, right);
      wrap.appendChild(head);

      // Item's colortable.data presets (exact MabiWiki dyeOf presets!)
      const presets = (eq.presets && eq.presets[idx]) || [];
      if (presets.length) {
        const row = document.createElement('div');
        row.className = 'dye-presets-row';
        const pl = document.createElement('span');
        pl.className = 'dye-presets-label';
        pl.textContent = 'Table:';
        row.appendChild(pl);
        for (const pHex of presets) {
          const sw = document.createElement('button');
          sw.type = 'button';
          sw.className = 'swatch';
          sw.style.background = pHex;
          sw.title = pHex.toUpperCase();
          sw.onclick = () => applyDye(pHex);
          row.appendChild(sw);
        }
        wrap.appendChild(row);
      }

      // Popular pure/common dye shortcuts (Pure Black, Pure White, Red, Gold, Cyan, etc.)
      const quickRow = document.createElement('div');
      quickRow.className = 'dye-presets-row';
      const ql = document.createElement('span');
      ql.className = 'dye-presets-label';
      ql.textContent = 'Quick:';
      quickRow.appendChild(ql);
      const QUICK = ['#000000', '#1c1c1c', '#808080', '#ffffff', '#c01818', '#e86820', '#e8c438', '#2ea043', '#2090d0', '#6040c8', '#d858a8'];
      for (const qHex of QUICK) {
        const sw = document.createElement('button');
        sw.type = 'button';
        sw.className = 'swatch';
        sw.style.background = qHex;
        sw.title = qHex.toUpperCase();
        sw.onclick = () => applyDye(qHex);
        quickRow.appendChild(sw);
      }
      wrap.appendChild(quickRow);

      panel.appendChild(wrap);
    }
  }

  function renderSlotFilterBar() {
    const bar = $('slotFilterBar');
    bar.innerHTML = '';
    const opts = [{ v: 'all', l: 'All' }, ...activeEquipSlots().map((s) => ({ v: String(s.pocket), l: s.shortLabel || s.label }))];
    for (const o of opts) {
      const b = document.createElement('button');
      b.type = 'button';
      b.className = 'chip' + (state.browserSlotFilter === o.v ? ' active' : '');
      b.textContent = o.l;
      b.onclick = () => {
        state.browserSlotFilter = o.v;
        state.browserPage = 1;
        if (o.v !== 'all') state.selectedPocket = +o.v;
        renderSlotFilterBar();
        renderEquipRack();
        renderDyePanel();
        renderItemBrowser();
      };
      bar.appendChild(b);
    }
  }

  function getFilteredItems() {
    const q = ($('itemSearch').value || '').trim().toLowerCase();
    const r = currentRaceMeta();
    const slotFilter = state.browserSlotFilter;
    const enforce = state.enforceRestrictions;

    return state.db.wearableItems.filter((it) => {
      if (slotFilter !== 'all') {
        const want = +slotFilter;
        // Allow equipping 1H weapons (for Humans/Giants, or any weapon when unrestricted) into Left-Hand (pockets 12/13)
        if (isLeftWeaponPocket(want)) {
          const canDualWield = !enforce || (it.restr.isOneHand && r.raceTag !== 'elf');
          const okLeft = it.pocket === 12 || (it.pocket === 10 && canDualWield);
          if (!okLeft) return false;
        } else if (isRightWeaponPocket(want)) {
          const okRight = it.pocket === 10 || (!enforce && it.pocket === 12);
          if (!okRight) return false;
        } else if (it.pocket !== want) {
          return false;
        }
      }
      if (enforce) {
        if (!it.restr.races.has(r.raceTag) || !it.restr.genders.has(r.gender)) return false;
      }
      if (q) {
        if (!it.nameLower.includes(q) && !String(it.id).includes(q)) return false;
      }
      return true;
    });
  }

  function renderItemBrowser() {
    const grid = $('itemGrid');
    const items = getFilteredItems();
    const ws = activeWeaponPockets();
    $('browserCount').textContent = items.length.toLocaleString() + ' items';
    const limit = state.browserPage * 80;
    const shown = items.slice(0, limit);
    grid.innerHTML = '';

    for (const it of shown) {
      const targetPocket = state.browserSlotFilter !== 'all'
        ? +state.browserSlotFilter
        : (it.pocket === 10 ? ws.r : it.pocket === 12 ? ws.l : it.pocket);
      const isEquipped = state.char.slots[targetPocket] && state.char.slots[targetPocket].id === it.id;

      const card = document.createElement('div');
      card.className = 'item-card' + (isEquipped ? ' equipped' : '');
      card.title = it.name + ' (ID ' + it.id + ')';

      const iconWrap = document.createElement('div');
      iconWrap.className = 'item-icon';
      let img = null;
      if (it.icon && (state.packs.has('gfx/image/' + it.icon + '.dds') || state.db.guiDds.has(it.icon))) {
        img = document.createElement('img');
        img.alt = '';
        iconWrap.appendChild(img);
      } else {
        iconWrap.textContent = '#' + it.id;
      }

      const meta = document.createElement('div');
      meta.className = 'item-meta';
      const nm = document.createElement('div');
      nm.className = 'item-name';
      nm.textContent = it.name;
      const sub = document.createElement('div');
      sub.className = 'item-sub';
      const slObj = EQUIP_SLOTS.find((s) => s.pocket === it.pocket);
      sub.textContent = 'ID ' + it.id + (slObj ? ' · ' + (slObj.shortLabel || slObj.label) : '');
      meta.append(nm, sub);

      card.append(iconWrap, meta);
      card.onclick = () => equipItemInPocket(targetPocket, it.id);
      grid.appendChild(card);
      if (img) requestDdsIcon(it.icon, img, it.row);
    }

    const moreBtn = $('btnLoadMoreItems');
    if (items.length > limit) {
      moreBtn.classList.remove('hidden');
      moreBtn.textContent = 'Load more (' + (items.length - limit) + ' remaining)...';
    } else {
      moreBtn.classList.add('hidden');
    }
  }

  function renderAnimList() {
    const listEl = $('animList');
    const q = ($('animSearch').value || '').trim().toLowerCase();
    const cat = state.animCategory;
    const filtered = state.availableAnims.filter((a) => {
      if (cat !== 'all' && a.cat !== cat) return false;
      if (q && !a.label.toLowerCase().includes(q) && !a.tag.toLowerCase().includes(q) && !a.key.toLowerCase().includes(q)) return false;
      return true;
    });
    $('animCount').textContent = filtered.length + '';
    listEl.innerHTML = '';

    for (const a of filtered.slice(0, 200)) {
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'anim-item' + (a.path === state.currentAnimPath ? ' active' : '');
      const lbl = document.createElement('span');
      lbl.textContent = a.label;
      const tag = document.createElement('span');
      tag.className = 'anim-tag';
      tag.textContent = a.tag;
      btn.append(lbl, tag);
      btn.onclick = () => selectAnimation(a);
      listEl.appendChild(btn);
    }
  }

  // ======================================================================================
  // Live Game Sync: Load From Game / Apply to Game / Revert Game
  // ======================================================================================

  async function loadFromGame(silent) {
    if (!state.kananBase) {
      if (!silent) showToast('Not connected to game client', 'err');
      return false;
    }
    try {
      const r = await fetch(state.kananBase + '/api/character');
      if (!r.ok) {
        const j = await r.json().catch(() => ({}));
        if (!silent) showToast(j.error || 'Log into a character in-game first', 'err');
        return false;
      }
      const data = await r.json();
      if (!data || !data.ok) {
        if (!silent) showToast((data && data.error) || 'Character not available', 'err');
        return false;
      }

      const prevRaceId = state.char.raceId;
      const raceId = RACES.some((x) => x.id === data.raceId) ? data.raceId : 10001;
      if (!silent && prevRaceId && prevRaceId !== raceId) {
        saveRaceProfile(prevRaceId, state.char);
      }
      state.char.name = data.name || 'Character';
      state.activeTemplateId = null;
      state.char.raceId = raceId;
      state.char.hoodUp = false;
      state.char.spreadWings = true;
      if ($('chkHoodUp')) $('chkHoodUp').checked = false;
      if ($('chkSpreadWings')) $('chkSpreadWings').checked = true;
      state.char.age = data.age || 17;
      state.char.scales = {
        height: Number.isFinite(data.scaleHeight) && data.scaleHeight > 0.2 ? data.scaleHeight : 1.0,
        fatness: Number.isFinite(data.scaleFatness) && data.scaleFatness > 0.2 ? data.scaleFatness : 1.0,
        upper: Number.isFinite(data.scaleUpper) && data.scaleUpper > 0.2 ? data.scaleUpper : 1.0,
        lower: Number.isFinite(data.scaleLower) && data.scaleLower > 0.2 ? data.scaleLower : 1.0,
      };

      state.char.skinColorId = data.skinColor || 16;
      state.char.skinHex = state.db.palette.get(state.char.skinColorId) || '#f2d4c0';
      state.char.eyeType = data.eyeType || 0;
      state.char.eyeColorId = data.eyeColor || 0;
      state.char.eyeHex = state.db.palette.get(state.char.eyeColorId) || '#3b6ea5';
      state.char.mouthType = data.mouthType || 0;

      const decodeGameColor = (raw, fallback, allowSmallPaletteIdx) => {
        if (raw == null) return fallback;
        const u = raw >>> 0;
        // Renderer2 pleione::CColor::SetRawValue: top nibble != 0 uses CPalette::GetColor(byte0)
        if (((u >>> 28) & 0xf) !== 0) {
          return state.db.palette.get(u & 0xff) || fallback;
        }
        if (allowSmallPaletteIdx && u > 0 && u < 256) {
          return state.db.palette.get(u) || fallback;
        }
        return S3D.hexColor(u & 0xffffff) || fallback;
      };

      const slots = data.slots || {};
      const rm = currentRaceMeta();
      state.char.faceId = (slots['3'] && slots['3'].id) || rm.defaultFace;
      state.char.hairId = (slots['4'] && slots['4'].id) || rm.defaultHair;
      if (slots['4'] && slots['4'].colors && slots['4'].colors[0] != null) {
        const c0 = slots['4'].colors[0] >>> 0;
        state.char.hairColorId = (((c0 >>> 28) & 0xf) !== 0) ? (c0 & 0xff) : c0;
        state.char.hairHex = decodeGameColor(c0, '#4a3525', true);
      }

      state.char.activeWeaponSet = data.weaponSet === 1 ? 1 : 0;
      syncWeaponSlotSelectionToActiveSet();

      state.char.slots = {};
      for (const pocket of ALL_EQUIP_POCKETS) {
        const s = slots[String(pocket)];
        if (!s || !s.id) continue;
        const item = state.db.itemsById.get(+s.id);
        if (!item) continue;
        const { defaults, presets } = await resolveItemDefaults(item);
        const colors = [0, 1, 2].map((i) => {
          const raw = s.colors && s.colors[i];
          return decodeGameColor(raw, defaults[i], false);
        });
        state.char.slots[pocket] = { id: item.id, colors, defaults, presets };
      }
      saveCurrentRaceProfile();

      state.currentAnimPath = null;
      renderRaceGrid();
      renderAppearancePickers();
      renderSlotFilterBar();
      renderEquipRack();
      renderDyePanel();
      renderItemBrowser();
      rebuildAnimationList(true);
      await scheduleRebuild(false);
      showToast('Loaded ' + state.char.name + ' from game', 'ok');
      return true;
    } catch (e) {
      console.error('[MabiCharSim] loadFromGame failed:', e);
      if (!silent) showToast('Failed to read character from game', 'err');
      return false;
    }
  }

  function hexToMabiColor(hex) {
    const clean = S3D.hexColor(hex) || '#ffffff';
    // Verified Renderer2 pleione::CColor::SetRawValue: top nibble 0x0 = direct 24-bit 0x00RRGGBB
    // (top nibble 0x1..0xF triggers CPalette::GetColor(byte0) instead of RGB!)
    return parseInt(clean.slice(1), 16) >>> 0;
  }

  function nearestPaletteId(hex, list) {
    const [r, g, b] = S3D.hexRgb(hex);
    let bestId = 0, bestD = Infinity;
    for (const s of list) {
      const [sr, sg, sb] = S3D.hexRgb(s.hex);
      const d = (r - sr) ** 2 + (g - sg) ** 2 + (b - sb) ** 2;
      if (d < bestD) { bestD = d; bestId = s.id; }
    }
    return bestId;
  }

  async function applyToGame() {
    if (!state.kananBase) {
      showToast('Not connected to game client', 'err');
      return;
    }
    const itemFlags = (id) => {
      const it = state.db.itemsById.get(+id);
      const row = it && it.row;
      if (!row) return { isTwoHand: false, isUsingC4Layer: false };
      const at = +(row.Attr_Type || 0);
      const useC4Raw = String(row.App_UseC4Layer || '').trim().toLowerCase();
      return {
        isTwoHand: at === 8 || at === 10,
        isUsingC4Layer: !!useC4Raw && useC4Raw !== '0' && useC4Raw !== 'false',
      };
    };

    const payload = {
      raceId: state.char.raceId,
      age: Math.max(10, Math.min(25, Math.round(state.char.age || 17))),
      hoodUp: !!state.char.hoodUp,
      skinColor: nearestPaletteId(state.char.skinHex, state.db.skinColors),
      eyeType: state.char.eyeType,
      eyeColor: nearestPaletteId(state.char.eyeHex, state.db.eyeColors),
      mouthType: state.char.mouthType,
      scaleHeight: state.char.scales.height,
      scaleFatness: state.char.scales.fatness,
      scaleUpper: state.char.scales.upper,
      scaleLower: state.char.scales.lower,
      slots: {
        '3': { id: state.char.faceId, colors: [0x00808080, 0x00808080, 0x00808080], ...itemFlags(state.char.faceId) },
        '4': { id: state.char.hairId, colors: [hexToMabiColor(state.char.hairHex), 0x00808080, 0x00808080], ...itemFlags(state.char.hairId) },
      },
    };
    for (const pocket of ALL_EQUIP_POCKETS) {
      const eq = state.char.slots[pocket];
      payload.slots[String(pocket)] = eq
        ? { id: eq.id, colors: eq.colors.map(hexToMabiColor), ...itemFlags(eq.id) }
        : { id: 0, colors: [0x00ffffff, 0x00ffffff, 0x00ffffff], isTwoHand: false, isUsingC4Layer: false };
    }

    try {
      const r = await fetch(state.kananBase + '/api/apply', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload),
      });
      const j = await r.json().catch(() => ({}));
      if (r.ok && j.ok) {
        state.hasAppliedToGame = true;
        showToast(j.message || 'Applied to in-game client!', 'ok');
      } else {
        showToast(j.error || 'Could not apply to game client', 'err');
      }
    } catch (e) {
      showToast('Lost connection to game client', 'err');
    }
  }

  async function revertGame() {
    if (!state.kananBase) return;
    try {
      const r = await fetch(state.kananBase + '/api/revert', { method: 'POST' });
      const j = await r.json().catch(() => ({}));
      if (r.ok && j.ok) {
        state.hasAppliedToGame = false;
        showToast(j.message || 'Reverted in-game character appearance', 'ok');
      } else {
        showToast(j.error || 'Nothing to revert', 'err');
      }
    } catch (e) {
      showToast('Lost connection to game client', 'err');
    }
  }

  // ======================================================================================
  // Templates (Save / Load / JSON Import & Export)
  // ======================================================================================

  function readSavedTemplates() {
    try {
      const raw = localStorage.getItem(LS_TEMPLATES_KEY);
      if (raw) {
        const parsed = JSON.parse(raw);
        if (Array.isArray(parsed)) {
          state.savedTemplatesCache = parsed;
          return parsed;
        }
      }
    } catch (e) {}
    return Array.isArray(state.savedTemplatesCache) ? state.savedTemplatesCache.slice() : [];
  }
  function writeSavedTemplates(list) {
    state.savedTemplatesCache = list.slice();
    try { localStorage.setItem(LS_TEMPLATES_KEY, JSON.stringify(list)); } catch (e) {}
    idbSet(LS_TEMPLATES_KEY, list).catch(() => {});
  }
  async function hydrateSavedTemplates() {
    const ls = readSavedTemplates();
    if (ls.length) return;
    try {
      const idbList = await idbGet(LS_TEMPLATES_KEY);
      if (Array.isArray(idbList) && idbList.length) {
        state.savedTemplatesCache = idbList;
        try { localStorage.setItem(LS_TEMPLATES_KEY, JSON.stringify(idbList)); } catch (e) {}
      }
    } catch (e) {}
  }

  function makeTemplateId() {
    return 'tpl_' + Date.now().toString(36) + '_' + Math.random().toString(36).slice(2, 7);
  }

  function exportCharSnapshot(name, id) {
    const slots = {};
    for (const pocket of ALL_EQUIP_POCKETS) {
      const eq = state.char.slots[pocket];
      if (eq) slots[pocket] = { id: eq.id, colors: eq.colors.slice() };
    }
    return {
      version: 1,
      id: id || makeTemplateId(),
      name: name || state.char.name || 'Character',
      raceId: state.char.raceId,
      age: state.char.age || 17,
      scales: { ...state.char.scales },
      skinColorId: state.char.skinColorId,
      skinHex: state.char.skinHex,
      faceId: state.char.faceId,
      hairId: state.char.hairId,
      hairColorId: state.char.hairColorId,
      hairHex: state.char.hairHex,
      eyeType: state.char.eyeType,
      eyeColorId: state.char.eyeColorId,
      eyeHex: state.char.eyeHex,
      mouthType: state.char.mouthType,
      activeWeaponSet: state.char.activeWeaponSet === 1 ? 1 : 0,
      hoodUp: state.char.hoodUp,
      spreadWings: state.char.spreadWings,
      effectsEnabled: state.char.effectsEnabled,
      updatedAt: Date.now(),
      slots,
    };
  }

  function saveCurrentTemplate(explicitName) {
    const list = readSavedTemplates();
    const trimmed = explicitName != null ? String(explicitName).trim() : '';
    let name = trimmed || (state.char.name || '').trim() || currentRaceMeta().label;
    let existingIdx = -1;

    if (trimmed) {
      // Explicit name from modal: match existing by name (case-insensitive) or active ID if same name
      const low = trimmed.toLowerCase();
      existingIdx = list.findIndex((t) => (t.name || '').trim().toLowerCase() === low);
    } else if (state.activeTemplateId) {
      // Quick-save on an already-saved/loaded template: update it in place
      existingIdx = list.findIndex((t) => t.id && t.id === state.activeTemplateId);
      if (existingIdx >= 0 && list[existingIdx].name) name = list[existingIdx].name;
    } else {
      // Quick-save on a brand-new unsaved template: avoid clobbering an existing template of the same generic name
      const taken = new Set(list.map((t) => (t.name || '').trim().toLowerCase()));
      if (taken.has(name.toLowerCase())) {
        let n = 2;
        while (taken.has((name + ' (' + n + ')').toLowerCase())) n++;
        name = name + ' (' + n + ')';
      }
    }

    const keepId = existingIdx >= 0 ? (list[existingIdx].id || makeTemplateId()) : makeTemplateId();
    const snap = exportCharSnapshot(name, keepId);
    const updated = existingIdx >= 0;
    if (updated) list.splice(existingIdx, 1);
    list.unshift(snap);
    writeSavedTemplates(list);

    state.activeTemplateId = snap.id;
    state.char.name = snap.name;
    updateCharBadge();
    if ($('templateNameInput')) $('templateNameInput').value = snap.name;
    if ($('templatesModal') && !$('templatesModal').classList.contains('hidden')) renderTemplatesModal();
    showToast((updated ? 'Updated template: ' : 'Saved template: ') + snap.name, 'ok');
    return snap;
  }

  async function applyCharSnapshot(snap) {
    if (!snap || !snap.raceId) return;
    const prevRaceId = state.char.raceId;
    const nextRaceId = RACES.some((r) => r.id === +snap.raceId) ? +snap.raceId : 10001;
    if (prevRaceId && prevRaceId !== nextRaceId) {
      saveRaceProfile(prevRaceId, state.char);
    }
    state.activeTemplateId = snap.id || null;
    state.char.name = snap.name || 'Template';
    state.char.raceId = nextRaceId;
    state.char.age = Number.isFinite(+snap.age) && +snap.age >= 10 && +snap.age <= 25 ? +snap.age : 17;
    if ($('inAge')) $('inAge').value = String(state.char.age);
    state.char.scales = {
      height: (snap.scales && +snap.scales.height) || 1.0,
      fatness: (snap.scales && +snap.scales.fatness) || 1.0,
      upper: (snap.scales && +snap.scales.upper) || 1.0,
      lower: (snap.scales && +snap.scales.lower) || 1.0,
    };
    state.char.skinColorId = snap.skinColorId ?? 16;
    state.char.skinHex = S3D.hexColor(snap.skinHex) || '#f2d4c0';
    state.char.faceId = +snap.faceId || currentRaceMeta().defaultFace;
    state.char.hairId = +snap.hairId || currentRaceMeta().defaultHair;
    state.char.hairColorId = snap.hairColorId ?? 0;
    state.char.hairHex = S3D.hexColor(snap.hairHex) || '#4a3525';
    state.char.eyeType = +snap.eyeType || 0;
    state.char.eyeColorId = snap.eyeColorId ?? 3;
    state.char.eyeHex = S3D.hexColor(snap.eyeHex) || '#3b6ea5';
    state.char.mouthType = +snap.mouthType || 0;
    state.char.activeWeaponSet = snap.activeWeaponSet === 1 ? 1 : 0;
    syncWeaponSlotSelectionToActiveSet();
    state.char.hoodUp = !!snap.hoodUp;
    $('chkHoodUp').checked = state.char.hoodUp;
    if (typeof snap.spreadWings === 'boolean') {
      state.char.spreadWings = snap.spreadWings;
      if ($('chkSpreadWings')) $('chkSpreadWings').checked = state.char.spreadWings;
    }
    if (typeof snap.effectsEnabled === 'boolean') {
      state.char.effectsEnabled = snap.effectsEnabled;
      if ($('chkItemEffects')) $('chkItemEffects').checked = state.char.effectsEnabled;
      if (state.viewport) state.viewport.setEffectsEnabled(state.char.effectsEnabled);
    }

    state.char.slots = {};
    for (const [pStr, s] of Object.entries(snap.slots || {})) {
      const pocket = +pStr;
      const item = state.db.itemsById.get(+s.id);
      if (!item) continue;
      const { defaults, presets } = await resolveItemDefaults(item);
      const colors = [0, 1, 2].map((i) => S3D.hexColor(s.colors && s.colors[i]) || defaults[i]);
      state.char.slots[pocket] = { id: item.id, colors, defaults, presets };
    }
    saveCurrentRaceProfile();
    state.currentAnimPath = null;
    renderRaceGrid();
    updateCharBadge();
    renderAppearancePickers();
    renderSlotFilterBar();
    renderEquipRack();
    renderDyePanel();
    renderItemBrowser();
    rebuildAnimationList(false);
    await scheduleRebuild(false);
  }

  function renderTemplatesModal() {
    const list = readSavedTemplates();
    const wrap = $('savedTemplatesList');
    wrap.innerHTML = '';
    if (!list.length) {
      wrap.innerHTML = '<div class="muted-note">No saved templates yet. Give your character a name above and click Save Current.</div>';
      return;
    }
    list.forEach((tpl, i) => {
      const row = document.createElement('div');
      row.className = 'template-row';
      const r = RACES.find((x) => x.id === tpl.raceId);
      const info = document.createElement('div');
      info.className = 'template-info';
      const nm = document.createElement('div');
      nm.className = 'template-name';
      nm.textContent = tpl.name || ('Template #' + (i + 1));
      const sub = document.createElement('div');
      sub.className = 'template-sub';
      sub.textContent = (r ? r.label : 'Character') + ' · ' + Object.keys(tpl.slots || {}).length + ' item(s)';
      info.append(nm, sub);

      const btns = document.createElement('div');
      btns.className = 'template-btns';
      const loadB = document.createElement('button');
      loadB.className = 'btn btn-primary btn-sm';
      loadB.textContent = 'Load';
      loadB.onclick = async () => {
        await applyCharSnapshot(tpl);
        $('templatesModal').classList.add('hidden');
        showToast('Loaded template: ' + tpl.name, 'ok');
      };
      const delB = document.createElement('button');
      delB.className = 'btn btn-danger btn-sm';
      delB.textContent = 'Delete';
      delB.onclick = () => {
        if (tpl.id && tpl.id === state.activeTemplateId) state.activeTemplateId = null;
        const next = readSavedTemplates().filter((_, idx) => idx !== i);
        writeSavedTemplates(next);
        renderTemplatesModal();
      };
      btns.append(loadB, delB);
      row.append(info, btns);
      wrap.appendChild(row);
    });
  }

  // ======================================================================================
  // Boot & Event Wiring
  // ======================================================================================

  async function bootWithPacks(packs, fromKanan) {
    state.packs = packs;
    await parseAllDatabases(packs);
    setSetupProgress('Starting 3D character viewport...', 98, false);

    state.viewport = new S3D.CharacterViewport($('viewport'), root.THREE, packs);
    state.viewport.onTimeUpdate = (cur, dur, playing) => {
      const scrub = $('aniScrubber');
      scrub.max = Math.max(1, Math.round(dur));
      scrub.value = Math.round(cur);
      $('aniTimeLabel').textContent = (cur / 1000).toFixed(2) + 's / ' + (dur / 1000).toFixed(2) + 's';
      $('btnPlayPause').textContent = playing ? 'Pause' : 'Play';
    };

    $('setupModal').classList.add('hidden');
    await hydrateSavedTemplates();

    renderRaceGrid();
    renderSlotFilterBar();
    renderAppearancePickers();
    renderEquipRack();
    renderItemBrowser();
    rebuildAnimationList(true);

    // If connected to live Kanan client, auto-load the current logged-in character!
    let loadedLive = false;
    if (state.kananOnline) {
      loadedLive = await loadFromGame(true);
    }
    if (!loadedLive) {
      const saved = await restoreRaceProfile(10001);
      applyProfileToChar(saved || createDefaultRaceProfile(10001));
      await switchRace(10001, true);
    }

    // Periodic live connection check
    setInterval(pollKanan, 5000);
  }

  function bindUI() {
    // Tabs
    document.querySelectorAll('.tab').forEach((btn) => {
      btn.onclick = () => {
        document.querySelectorAll('.tab').forEach((b) => b.classList.toggle('active', b === btn));
        document.querySelectorAll('.tab-panel').forEach((p) => p.classList.toggle('active', p.id === 'tab-' + btn.dataset.tab));
      };
    });

    // Global Race/Gender Restrictions toggle (ON by default)
    $('chkRestrictions').onchange = async (e) => {
      state.enforceRestrictions = !!e.target.checked;
      const badge = $('restrictionBadge');
      badge.textContent = state.enforceRestrictions ? 'ON' : 'OFF';
      badge.className = 'pill-small ' + (state.enforceRestrictions ? 'on' : 'off');
      state.browserPage = 1;
      if (state.enforceRestrictions) {
        enforceWeaponHandedness(10);
        enforceWeaponHandedness(11);
      }
      renderAppearancePickers();
      renderEquipRack();
      renderItemBrowser();
      await scheduleRebuild(true);
      showToast(state.enforceRestrictions ? 'Race & gender restrictions ON' : 'Restrictions OFF — all items & styles unlocked!', '');
    };

    // Age numeric input + quick presets
    const applyAge = (ageVal) => {
      const age = Math.max(10, Math.min(25, Math.round(Number(ageVal) || 17)));
      state.char.age = age;
      const h = AGE_HEIGHT[Math.min(17, age)] || 1.0;
      state.char.scales.height = h;
      if ($('inAge')) $('inAge').value = String(age);
      $('slHeight').value = h;
      $('valHeight').value = h.toFixed(2);
      saveCurrentRaceProfile();
      if (state.viewport) state.viewport.setScales(state.char.scales);
    };
    if ($('inAge')) {
      $('inAge').onchange = (e) => applyAge(e.target.value);
    }
    document.querySelectorAll('.age-presets .chip').forEach((ch) => {
      ch.onclick = () => applyAge(ch.dataset.age);
    });

    // Body scale sliders + editable numeric inputs
    const bindScale = (slId, valId, key) => {
      const sl = $(slId), num = $(valId);
      const min = parseFloat(sl.min) || 0.5, max = parseFloat(sl.max) || 1.6;
      sl.oninput = (e) => {
        const v = parseFloat(e.target.value);
        state.char.scales[key] = v;
        num.value = v.toFixed(2);
        saveCurrentRaceProfile();
        if (state.viewport) state.viewport.setScales(state.char.scales);
      };
      const commitNum = () => {
        const raw = parseFloat(num.value);
        if (!Number.isFinite(raw)) { num.value = state.char.scales[key].toFixed(2); return; }
        const v = Math.max(min, Math.min(max, raw));
        state.char.scales[key] = v;
        sl.value = v;
        num.value = v.toFixed(2);
        saveCurrentRaceProfile();
        if (state.viewport) state.viewport.setScales(state.char.scales);
      };
      num.onchange = commitNum;
      num.oninput = () => {
        const raw = parseFloat(num.value);
        if (!Number.isFinite(raw)) return;
        const v = Math.max(min, Math.min(max, raw));
        state.char.scales[key] = v;
        sl.value = v;
        saveCurrentRaceProfile();
        if (state.viewport) state.viewport.setScales(state.char.scales);
      };
    };
    bindScale('slHeight', 'valHeight', 'height');
    bindScale('slFatness', 'valFatness', 'fatness');
    bindScale('slUpper', 'valUpper', 'upper');
    bindScale('slLower', 'valLower', 'lower');

    $('btnResetScales').onclick = () => {
      state.char.scales = { height: 1, fatness: 1, upper: 1, lower: 1 };
      saveCurrentRaceProfile();
      renderAppearancePickers();
      if (state.viewport) state.viewport.setScales(state.char.scales);
    };

    // Custom hex pickers for skin / hair / eye
    const bindColorPair = (pickerId, hexId, charKey, vpKey) => {
      const apply = (val) => {
        const c = S3D.hexColor(val);
        if (!c) return;
        state.char[charKey] = c;
        $(pickerId).value = c;
        $(hexId).value = c.toUpperCase();
        saveCurrentRaceProfile();
        if (state.viewport) state.viewport.setColors({ [vpKey]: c });
      };
      $(pickerId).oninput = (e) => apply(e.target.value);
      $(hexId).onchange = (e) => apply(e.target.value);
    };
    bindColorPair('skinColorPicker', 'skinColorHex', 'skinHex', 'skin');
    bindColorPair('hairColorPicker', 'hairColorHex', 'hairHex', 'hair');
    bindColorPair('eyeColorPicker', 'eyeColorHex', 'eyeHex', 'eye');

    // Appearance search inputs
    $('hairSearch').oninput = () => renderAppearancePickers();
    $('faceSearch').oninput = () => renderAppearancePickers();
    $('eyeSearch').oninput = () => renderAppearancePickers();
    $('mouthSearch').oninput = () => renderAppearancePickers();

    // Equipment controls & Weapon Set I / II toggles (sidebar + 3D stage bar)
    document.querySelectorAll('.wset-btn').forEach((btn) => {
      btn.onclick = () => setActiveWeaponSet(+btn.dataset.wset);
    });
    $('btnClearAllGear').onclick = async () => {
      state.char.slots = {};
      saveCurrentRaceProfile();
      updateWeaponSetToggleUI();
      renderEquipRack();
      renderDyePanel();
      renderItemBrowser();
      rebuildAnimationList(true);
      await scheduleRebuild(true);
    };
    $('btnResetSlotDyes').onclick = () => {
      const eq = state.char.slots[state.selectedPocket];
      if (!eq) return;
      eq.colors = eq.defaults.slice();
      saveCurrentRaceProfile();
      if (state.viewport) state.viewport.setColors({ slotColors: { [state.selectedPocket]: eq.colors } });
      renderEquipRack();
      renderDyePanel();
    };
    $('itemSearch').oninput = () => { state.browserPage = 1; renderItemBrowser(); };
    $('btnLoadMoreItems').onclick = () => { state.browserPage++; renderItemBrowser(); };

    // Animation controls
    $('btnPlayPause').onclick = () => {
      if (!state.viewport) return;
      state.viewport.setAniPlaying(!state.viewport.aniPlaying);
    };
    $('chkLoop').onchange = (e) => { if (state.viewport) state.viewport.aniLoop = !!e.target.checked; };
    $('selSpeed').onchange = (e) => { if (state.viewport) state.viewport.aniSpeed = parseFloat(e.target.value) || 1; };
    $('aniScrubber').oninput = (e) => {
      if (!state.viewport) return;
      state.viewport.setAniPlaying(false);
      state.viewport.setAniTime(parseFloat(e.target.value) || 0);
    };
    $('animSearch').oninput = () => renderAnimList();
    document.querySelectorAll('#animCategoryBar .chip').forEach((ch) => {
      ch.onclick = () => {
        state.animCategory = ch.dataset.cat;
        document.querySelectorAll('#animCategoryBar .chip').forEach((x) => x.classList.toggle('active', x === ch));
        renderAnimList();
      };
    });

    // Sidebar toggle (for small screens / full-width preview)
    if ($('btnToggleSidebar')) {
      $('btnToggleSidebar').onclick = () => {
        const sb = document.querySelector('.sidebar');
        if (sb) {
          sb.classList.toggle('collapsed');
          if (state.viewport) setTimeout(() => state.viewport.resize(), 0);
        }
      };
    }

    // MabiWiki-style 3D Navigation Pad buttons
    if ($('btnNavZoomIn')) $('btnNavZoomIn').onclick = () => state.viewport && state.viewport.zoomBy(0.8);
    if ($('btnNavZoomOut')) $('btnNavZoomOut').onclick = () => state.viewport && state.viewport.zoomBy(1.25);
    if ($('btnNavUp')) $('btnNavUp').onclick = () => state.viewport && state.viewport.panBy(0, 0.2);
    if ($('btnNavDown')) $('btnNavDown').onclick = () => state.viewport && state.viewport.panBy(0, -0.2);
    if ($('btnNavLeft')) $('btnNavLeft').onclick = () => state.viewport && state.viewport.panBy(-0.2, 0);
    if ($('btnNavRight')) $('btnNavRight').onclick = () => state.viewport && state.viewport.panBy(0.2, 0);
    if ($('btnNavReset')) $('btnNavReset').onclick = () => state.viewport && state.viewport.setCameraPreset('front');

    // Viewport stage bar (solid background, camera presets, auto-rotate, hood, PNG)
    const setBg = (hex) => {
      const c = S3D.hexColor(hex) || '#1e222a';
      $('bgPicker').value = c;
      document.querySelector('.stage').style.background = c;
      if (state.viewport) state.viewport.setBackground(c);
    };
    $('bgPicker').oninput = (e) => setBg(e.target.value);
    document.querySelectorAll('.bg-dot').forEach((d) => { d.onclick = () => setBg(d.dataset.bg); });
    document.querySelectorAll('[data-cam]').forEach((b) => {
      b.onclick = () => { if (state.viewport) state.viewport.setCameraPreset(b.dataset.cam); };
    });
    $('chkAutoRotate').onchange = (e) => { if (state.viewport) state.viewport.setAutoRotate(e.target.checked); };
    $('chkHoodUp').onchange = async (e) => {
      state.char.hoodUp = !!e.target.checked;
      saveCurrentRaceProfile();
      await scheduleRebuild(true);
    };
    $('chkSpreadWings').onchange = async (e) => {
      state.char.spreadWings = !!e.target.checked;
      saveCurrentRaceProfile();
      await scheduleRebuild(true);
    };
    $('chkEffects').onchange = (e) => {
      state.char.effectsEnabled = !!e.target.checked;
      if (state.viewport) state.viewport.setEffectsEnabled(state.char.effectsEnabled);
    };
    $('btnScreenshot').onclick = () => {
      if (!state.viewport) return;
      const url = state.viewport.takeScreenshot();
      const a = document.createElement('a');
      a.href = url;
      a.download = (state.char.name || 'mabinogi-character').replace(/[^a-z0-9_-]+/gi, '_') + '.png';
      a.click();
      showToast('Saved PNG snapshot', 'ok');
    };

    // Topbar actions
    $('btnLoadGame').onclick = () => loadFromGame(false);
    $('btnApplyGame').onclick = () => applyToGame();
    $('btnRevertGame').onclick = () => revertGame();
    $('newTemplateSelect').onchange = async (e) => {
      const rid = +e.target.value;
      e.target.value = '';
      if (!rid) return;
      state.activeTemplateId = null;
      state.char.name = 'New ' + (RACES.find((x) => x.id === rid)?.label || 'Character');
      await switchRace(rid, false);
      saveCurrentRaceProfile();
      showToast('Created new ' + state.char.name + ' template', '');
    };
    $('btnQuickSave').onclick = () => saveCurrentTemplate();
    document.addEventListener('keydown', (e) => {
      if ((e.ctrlKey || e.metaKey) && e.code === 'KeyS' && state.viewport) {
        e.preventDefault();
        saveCurrentTemplate();
      }
    });

    // Templates modal
    $('btnTemplates').onclick = () => {
      $('templateNameInput').value = state.char.name || '';
      renderTemplatesModal();
      $('templatesModal').classList.remove('hidden');
    };
    $('btnCloseTemplates').onclick = () => $('templatesModal').classList.add('hidden');
    $('btnSaveTemplate').onclick = () => {
      saveCurrentTemplate($('templateNameInput').value);
    };
    $('templateNameInput').onkeydown = (e) => {
      if (e.key === 'Enter') {
        e.preventDefault();
        saveCurrentTemplate($('templateNameInput').value);
      }
    };
    $('btnExportJson').onclick = () => {
      const snap = exportCharSnapshot($('templateNameInput').value || state.char.name);
      const blob = new Blob([JSON.stringify(snap, null, 2)], { type: 'application/json' });
      const url = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = (snap.name || 'character').replace(/[^a-z0-9_-]+/gi, '_') + '.json';
      a.click();
      setTimeout(() => URL.revokeObjectURL(url), 5000);
    };
    $('importJsonInput').onchange = async (e) => {
      const f = e.target.files && e.target.files[0];
      e.target.value = '';
      if (!f) return;
      try {
        const snap = JSON.parse(await f.text());
        await applyCharSnapshot(snap);
        $('templatesModal').classList.add('hidden');
        showToast('Imported template: ' + (snap.name || f.name), 'ok');
      } catch (err) {
        showToast('Invalid JSON template file', 'err');
      }
    };

    // Setup folder / file pickers
    $('btnPickFolder').onclick = async () => {
      if (root.showDirectoryPicker) {
        try {
          const handle = await root.showDirectoryPicker({ id: 'mabinogi', mode: 'read' });
          await idbSet('folder', handle).catch(() => {});
          const files = await packFilesFromDir(handle);
          await openPacksFromFiles(files);
        } catch (e) {
          if (e && e.name !== 'AbortError') setSetupProgress('Could not open folder: ' + e.message, null, true);
        }
      } else {
        $('packFileInput').click();
      }
    };
    $('packFileInput').onchange = async (e) => {
      const files = [...(e.target.files || [])];
      e.target.value = '';
      if (files.length) await openPacksFromFiles(files);
    };
  }

  bindUI();
  tryAutoBoot();
})(typeof window !== 'undefined' ? window : globalThis);
