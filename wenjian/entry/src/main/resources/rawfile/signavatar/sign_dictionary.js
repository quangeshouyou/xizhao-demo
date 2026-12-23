/* sign_dictionary.js - 犀照「通用手语词典引擎（离线本地 · 可导入授权完整词表）」
 * 导出：浏览器 window.XZSignDictionary（需先加载 sign_dictionary_data.js）；Node module.exports（可 require 测试）
 *
 * 定位：
 *   词典只负责「词条数据 + 检索/学习索引」，不做语言推理；语义消歧由外部大模型语义层完成。
 *   内置数据为《国家通用手语词典》公开衍生整理的去重词目（8202 词，官方 8214 词），
 *   仅含词目/拼音/拼音首字母/分类/变体数，不含原书释义与手势图；非官方授权全量版。
 *   通过 importData 可导入用户或授权方持有的完整官方词表（JSON/CSV/TSV），字段映射、去重、覆盖/增量合并。
 *
 * 事件/回调：ready 同步为 true；onReady(cb)/load(cb) 立即回调，保持异步接口兼容。
 */
(function (root, factory) {
  'use strict';
  var DATA = null;
  if (root && root.XZ_SIGN_DICT) DATA = root.XZ_SIGN_DICT;
  if (!DATA && typeof module !== 'undefined' && module.exports) {
    try { DATA = require('./sign_dictionary_data.js'); } catch (e) { DATA = null; }
  }
  var api = factory(root, DATA);
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
  if (root) {
    try { root.XZSignDictionary = api; } catch (e) {}
  }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this), function (root, DATA) {
  'use strict';

  var VERSION = '1.0';
  var OFFICIAL_TOTAL = (DATA && DATA.officialTotal) || 8214;

  /* 分类顺序（内置数据粗分类；导入数据可自带分类） */
  var DEFAULT_CATEGORY = '其他';

  /* 内部存储 */
  var store = {};                 /* word -> entry */
  var order = [];                 /* word 列表（保持插入/导入顺序） */
  var norm = {};                  /* word -> 检索索引 */
  var idxInitial = {};            /* 首字母 -> [word] */
  var idxCategory = {};           /* 分类 -> [word] */
  var sourceList = [];            /* 来源记录 */
  var importedCount = 0;
  var builtinCount = 0;
  var officialFull = false;
  var lastUpdatedAt = 0;

  /* ================================================================== */
  /* 小工具                                                              */
  /* ================================================================== */
  function hasOwn(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }
  function trimStr(v) { return (v == null ? '' : String(v)).replace(/^\s+|\s+$/g, ''); }
  function errText(e) { return String((e && e.message) ? e.message : e); }

  /* 声调字符 -> 无调字母；ü -> v */
  var TONE_MAP = {
    'ā': 'a', 'á': 'a', 'ǎ': 'a', 'à': 'a', 'ē': 'e', 'é': 'e', 'ě': 'e', 'è': 'e',
    'ī': 'i', 'í': 'i', 'ǐ': 'i', 'ì': 'i', 'ō': 'o', 'ó': 'o', 'ǒ': 'o', 'ò': 'o',
    'ū': 'u', 'ú': 'u', 'ǔ': 'u', 'ù': 'u', 'ǖ': 'v', 'ǘ': 'v', 'ǚ': 'v', 'ǜ': 'v',
    'ü': 'v', 'ń': 'n', 'ň': 'n', 'ǹ': 'n', 'ḿ': 'm', 'ê': 'e'
  };
  function normalizePinyin(s) {
    s = (s == null ? '' : String(s)).toLowerCase();
    var out = '', i, ch;
    for (i = 0; i < s.length; i++) {
      ch = s.charAt(i);
      if (TONE_MAP[ch]) ch = TONE_MAP[ch];
      if (ch === ' ' || ch === '\t' || ch === "'" || ch === '-' || ch === '·' || ch === '’') continue;
      out += ch;
    }
    return out;
  }
  /* 拼音首字母串：xie xie -> xx；非字母音节忽略（保留数字/字母） */
  function pinyinInitials(pinyin) {
    var parts = trimStr(pinyin).toLowerCase().split(/\s+/);
    var out = '', i;
    for (i = 0; i < parts.length; i++) {
      var p = parts[i];
      if (!p) continue;
      var c = p.charAt(0);
      if (c >= 'a' && c <= 'z' || c >= '0' && c <= '9') out += c;
    }
    return out;
  }
  function cleanWord(w) {
        w = trimStr(w).replace(/[\u0000-\u001f]/g, '');
    return w;
  }
  function cleanPinyin(p) {
    p = trimStr(p).toLowerCase();
    p = p.replace(/[’·\-]+/g, ' ').replace(/\s+/g, ' ');
    return p;
  }
  function cleanCategory(c) {
    c = trimStr(c);
    return c || DEFAULT_CATEGORY;
  }
  function capitalize(s) {
    if (!s) return '';
    return s.charAt(0).toUpperCase() + s.slice(1);
  }

  /* ================================================================== */
  /* 索引维护                                                            */
  /* ================================================================== */
  function buildNorm(e) {
    return {
      wordLower: e.word.toLowerCase(),
      py: normalizePinyin(e.pinyin),
      init: pinyinInitials(e.pinyin),
      catLower: String(e.category || '').toLowerCase(),
      descLower: String(e.desc || '').toLowerCase(),
      enLower: String(e.en || '').toLowerCase()
    };
  }
  function indexAdd(e) {
    var w = e.word;
    if (!hasOwn(store, w)) {
      order.push(w);
    }
    store[w] = e;
    norm[w] = buildNorm(e);
    var ini = e.initial || '#';
    if (!idxInitial[ini]) idxInitial[ini] = [];
    if (idxInitial[ini].indexOf(w) < 0) idxInitial[ini].push(w);
    var cat = e.category || DEFAULT_CATEGORY;
    if (!idxCategory[cat]) idxCategory[cat] = [];
    if (idxCategory[cat].indexOf(w) < 0) idxCategory[cat].push(w);
  }
  function indexRemoveCategory(w, cat) {
    var arr = idxCategory[cat];
    if (!arr) return;
    var i = arr.indexOf(w);
    if (i >= 0) arr.splice(i, 1);
    if (!arr.length) delete idxCategory[cat];
  }
  function indexRemoveInitial(w, ini) {
    var arr = idxInitial[ini];
    if (!arr) return;
    var i = arr.indexOf(w);
    if (i >= 0) arr.splice(i, 1);
    if (!arr.length) delete idxInitial[ini];
  }
  function addOrUpdate(e, mode) {
    var w = e.word;
    if (hasOwn(store, w)) {
      var old = store[w];
      var changed = false;
      var fields = ['pinyin', 'initial', 'category', 'desc', 'en', 'source', 'license'];
      var i, f;
      for (i = 0; i < fields.length; i++) {
        f = fields[i];
        var nv = e[f];
        if (nv !== undefined && nv !== null && String(nv) !== '' && String(nv) !== String(old[f] == null ? '' : old[f])) {
          changed = true;
        }
      }
      if (e.variants != null && Number(e.variants) > (Number(old.variants) || 0)) changed = true;
      if (!changed && !mode.forceUpdate) {
        mode.skipped++;
        return 'skipped';
      }
      /* 增量合并：非空字段覆盖，空字段保留旧值 */
      var merged = {};
      for (i in old) if (hasOwn(old, i)) merged[i] = old[i];
      for (i = 0; i < fields.length; i++) {
        f = fields[i];
        if (e[f] !== undefined && e[f] !== null && String(e[f]) !== '') merged[f] = e[f];
      }
      if (e.variants != null) merged.variants = Math.max(Number(e.variants) || 0, Number(old.variants) || 0);
      merged.updatedAt = Date.now();
      /* 若分类/首字母变化，移除旧索引 */
      if (old.category !== merged.category) indexRemoveCategory(w, old.category);
      if (old.initial !== merged.initial) indexRemoveInitial(w, old.initial);
      var wasCat = old.category, wasIni = old.initial;
      store[w] = merged;
      norm[w] = buildNorm(merged);
      var iniNow = merged.initial || '#';
      if (!idxInitial[iniNow]) idxInitial[iniNow] = [];
      if (idxInitial[iniNow].indexOf(w) < 0) idxInitial[iniNow].push(w);
      var catNow = merged.category || DEFAULT_CATEGORY;
      if (!idxCategory[catNow]) idxCategory[catNow] = [];
      if (idxCategory[catNow].indexOf(w) < 0) idxCategory[catNow].push(w);
      /* 若旧分类/旧首字母索引已被移除也无须处理 */
      void wasCat; void wasIni;
      mode.updated++;
      return 'updated';
    }
    e.createdAt = e.createdAt || Date.now();
    e.updatedAt = e.updatedAt || e.createdAt;
    indexAdd(e);
    mode.added++;
    return 'added';
  }

  function registerSource(src) {
    if (!src) return;
    var id = src.id || src.name || src.url || 'imported';
    for (var i = 0; i < sourceList.length; i++) {
      if (sourceList[i].id === id) {
        if (src.license && !sourceList[i].license) sourceList[i].license = src.license;
        if (src.url && !sourceList[i].url) sourceList[i].url = src.url;
        if (src.count) sourceList[i].count = src.count;
        return;
      }
    }
    sourceList.push({ id: id, name: src.name || id, url: src.url || '', license: src.license || '', count: src.count || 0, usage: src.usage || '' });
  }

  /* ================================================================== */
  /* 内置数据装载                                                        */
  /* ================================================================== */
  function loadBuiltin() {
    if (!DATA || !Array.isArray(DATA.words)) return 0;
    var fields = DATA.fields || ['word', 'pinyin', 'initial', 'category', 'variants'];
    var mode = { added: 0, updated: 0, skipped: 0 };
    var i, j;
    var srcId = (DATA.sources && DATA.sources[0] && DATA.sources[0].id) || 'builtin';
    var srcLicense = (DATA.sources && DATA.sources[0] && DATA.sources[0].license) || '';
    var n = 0;
    for (i = 0; i < DATA.words.length; i++) {
      var row = DATA.words[i], obj = {};
      if (Array.isArray(row)) {
        for (j = 0; j < fields.length; j++) obj[fields[j]] = row[j];
      } else if (row && typeof row === 'object') {
        obj = row;
      }
      var word = cleanWord(obj.word);
      if (!word) continue;
      var pinyin = cleanPinyin(obj.pinyin);
      var e = {
        word: word,
        pinyin: pinyin,
        initial: trimStr(obj.initial).toUpperCase() || (pinyin ? capitalize(pinyinInitials(pinyin).charAt(0)) : '#'),
        category: cleanCategory(obj.category),
        desc: trimStr(obj.desc),
        en: trimStr(obj.en),
        source: obj.source || srcId,
        license: obj.license || srcLicense,
        variants: obj.variants != null ? Number(obj.variants) || 1 : 1,
        origin: 'builtin'
      };
      if (e.initial === '') e.initial = '#';
      addOrUpdate(e, mode);
      n++;
    }
    builtinCount = order.length;
    if (DATA.sources && DATA.sources.length) {
      for (i = 0; i < DATA.sources.length; i++) registerSource(DATA.sources[i]);
    }
    if (DATA.isComplete === true && builtinCount >= OFFICIAL_TOTAL) officialFull = true;
    lastUpdatedAt = Date.now();
    return n;
  }

  /* ================================================================== */
  /* 公共对象 => 对外字段                                                 */
  /* ================================================================== */
  function publicEntry(e) {
    if (!e) return null;
    return {
      word: e.word, pinyin: e.pinyin, initial: e.initial, category: e.category,
      desc: e.desc || '', en: e.en || '', source: e.source || '', license: e.license || '',
      variants: e.variants || 1, origin: e.origin || 'builtin'
    };
  }
  function countWords() { return order.length; }
  function withPinyinCount() {
    var n = 0, i;
    for (i = 0; i < order.length; i++) if (store[order[i]].pinyin) n++;
    return n;
  }

  /* ================================================================== */
  /* list / get / categories                                             */
  /* ================================================================== */
  function list(opts) {
    opts = opts || {};
    var pool;
    var cat = opts.category ? trimStr(opts.category) : '';
    var ini = opts.initial ? trimStr(opts.initial).toUpperCase() : '';
    if (cat && ini) {
      var a = idxCategory[cat] || [];
      var b = idxInitial[ini] || [];
      /* 取交集（保持 a 的顺序） */
      var set = {};
      var k;
      for (k = 0; k < b.length; k++) set[b[k]] = true;
      pool = [];
      for (k = 0; k < a.length; k++) if (set[a[k]]) pool.push(a[k]);
    } else if (cat) {
      pool = (idxCategory[cat] || []).slice();
    } else if (ini) {
      pool = (idxInitial[ini] || []).slice();
    } else {
      pool = order.slice();
    }
    var total = pool.length;
    var offset = 0, limit = total;
    if (opts.page != null || opts.pageSize != null) {
      var ps = Number(opts.pageSize) || 50;
      var pg = Math.max(1, Number(opts.page) || 1);
      offset = (pg - 1) * ps;
      limit = ps;
    } else {
      if (opts.offset != null) offset = Math.max(0, Number(opts.offset) || 0);
      if (opts.limit != null) limit = Math.max(0, Number(opts.limit) || 0);
      else if (opts.all === true) limit = total;
    }
    var out = [];
    var end = Math.min(total, offset + limit);
    for (var i = offset; i < end; i++) {
      var e = store[pool[i]];
      if (e) out.push(publicEntry(e));
    }
    out.total = total;
    return out;
  }

  function get(word) {
    var w = cleanWord(word);
    if (!w) return null;
    if (hasOwn(store, w)) return publicEntry(store[w]);
    /* 大小写不敏感回退（ASCII 词） */
    var lw = w.toLowerCase();
    for (var i = 0; i < order.length; i++) {
      if (order[i].toLowerCase() === lw) return publicEntry(store[order[i]]);
    }
    return null;
  }

  function categories() {
    var out = [], k;
    for (k in idxCategory) {
      if (hasOwn(idxCategory, k) && idxCategory[k].length) out.push({ name: k, count: idxCategory[k].length });
    }
    out.sort(function (a, b) {
      if (b.count !== a.count) return b.count - a.count;
      if (a.name === DEFAULT_CATEGORY) return 1;
      if (b.name === DEFAULT_CATEGORY) return -1;
      return a.name < b.name ? -1 : (a.name > b.name ? 1 : 0);
    });
    return out;
  }

  /* ================================================================== */
  /* search(query, opts)                                                 */
  /* ================================================================== */
  function search(query, opts) {
    opts = opts || {};
    var q = trimStr(query);
    if (!q) return [];
    var ql = q.toLowerCase();
    var qn = normalizePinyin(q);
    var qWord = q.toUpperCase();
    var qInit = ql.replace(/\s+/g, '');
    var catFilter = opts.category ? trimStr(opts.category) : '';
    var iniFilter = opts.initial ? trimStr(opts.initial).toUpperCase() : '';
    var limit = opts.limit != null ? Math.max(0, Number(opts.limit) || 0) : 50;
    var pool;
    if (catFilter) pool = idxCategory[catFilter] || [];
    else if (iniFilter) pool = idxInitial[iniFilter] || [];
    else pool = order;

    var results = [];
    var i;
    for (i = 0; i < pool.length; i++) {
      var w = pool[i];
      var e = store[w];
      if (!e) continue;
      var m = norm[w];
      if (catFilter && e.category !== catFilter) continue;
      if (iniFilter && (e.initial || '#') !== iniFilter) continue;
      var score = 0;
      var kinds = [];
      /* 1) 词目精确/前缀/子串 */
      var pos = m.wordLower.indexOf(ql);
      if (pos === 0) {
        score += (m.wordLower === ql) ? 1000 : 520;
        kinds.push('word');
      } else if (pos > 0) {
        score += 320 - Math.min(120, pos * 10);
        kinds.push('word');
      }
      /* 2) 拼音全拼（去声调去空格） */
      if (qn) {
        if (m.py && m.py === qn) { score += 900; kinds.push('pinyin'); }
        else if (m.py && m.py.indexOf(qn) === 0) { score += 460; kinds.push('pinyin'); }
        else if (m.py && m.py.indexOf(qn) > 0) { score += 220; kinds.push('pinyin'); }
        /* 3) 拼音首字母 */
        if (m.init) {
          if (m.init === qInit) { score += 780; kinds.push('initials'); }
          else if (m.init.indexOf(qInit) === 0) { score += 360; kinds.push('initials'); }
          else if (qInit.length >= 2 && m.init.indexOf(qInit) > 0) { score += 140; kinds.push('initials'); }
        }
      }
      /* 4) 分类名 */
      if (e.category && (e.category === q || e.category.toLowerCase() === ql)) { score += 300; kinds.push('category'); }
      else if (e.category && e.category.toLowerCase().indexOf(ql) >= 0) { score += 60; kinds.push('category'); }
      /* 5) 释义/英文（导入数据可能带有） */
      if (m.descLower && m.descLower.indexOf(ql) >= 0) { score += 90; kinds.push('desc'); }
      if (m.enLower && m.enLower.indexOf(ql) >= 0) { score += 80; kinds.push('en'); }
      if (e.source && e.source.toLowerCase() === ql) { score += 10; kinds.push('source'); }
      void qWord;
      if (score > 0) {
        var item = publicEntry(e);
        item.score = score;
        item.match = kinds;
        results.push(item);
      }
    }
    results.sort(function (a, b) {
      if (b.score !== a.score) return b.score - a.score;
      if (a.word.length !== b.word.length) return a.word.length - b.word.length;
      return a.word < b.word ? -1 : (a.word > b.word ? 1 : 0);
    });
    if (limit > 0 && results.length > limit) results = results.slice(0, limit);
    return results;
  }

  /* ================================================================== */
  /* 导入：JSON / CSV / TSV                                              */
  /* ================================================================== */
  var FIELD_ALIASES = {
    word: ['word', 'w', '词目', '词语', '词', '手语词', '词汇', '名称', 'gloss', 'text', 'name', 'term', 'entry', 'headword', 'title'],
    pinyin: ['pinyin', '拼音', 'py', 'pinyin_full', 'pinyinFull', 'romanization', 'roman'],
    initial: ['initial', '首字母', 'letter', 'index', 'first', '首字'],
    category: ['category', '分类', '类别', '主题', 'theme', 'topic', 'class', 'group', 'type'],
    desc: ['desc', 'description', '描述', '手势描述', '释义', '解释', 'meaning', 'definition', 'note', '说明', '打法'],
    en: ['en', 'english', '英文', 'english_gloss', 'en_word', 'translation'],
    source: ['source', '来源', '出处'],
    license: ['license', '许可', '授权', 'licence'],
    variants: ['variants', '变体', '变体数', 'count', 'variant']
  };
  var CANONICAL = ['word', 'pinyin', 'initial', 'category', 'desc', 'en', 'source', 'license', 'variants'];

  function findKeyInObject(obj, field, mapping) {
    /* mapping: 规范字段 -> 源字段名 或 索引 */
    if (mapping && hasOwn(mapping, field)) {
      var mk = mapping[field];
      if (mk != null && hasOwn(obj, mk)) return mk;
    }
    var al = FIELD_ALIASES[field] || [field];
    /* 精确匹配（大小写不敏感） */
    var keys = Object.keys(obj);
    var i, j;
    for (i = 0; i < al.length; i++) {
      var a = String(al[i]).toLowerCase();
      for (j = 0; j < keys.length; j++) {
        if (String(keys[j]).toLowerCase() === a) return keys[j];
      }
    }
    /* 包含匹配（仅在无精确匹配时，避免误伤） */
    for (i = 0; i < al.length; i++) {
      var a2 = String(al[i]).toLowerCase();
      if (a2.length < 2) continue;
      for (j = 0; j < keys.length; j++) {
        if (String(keys[j]).toLowerCase().indexOf(a2) >= 0) return keys[j];
      }
    }
    return null;
  }

  function parseCSV(text, delim, opts) {
    opts = opts || {};
    var rows = [], row = [], cell = '', inQ = false, i = 0, n = text.length, ch;
    /* 去掉 BOM */
    if (text.charCodeAt(0) === 0xFEFF) i = 1;
    for (; i < n; i++) {
      ch = text.charAt(i);
      if (inQ) {
        if (ch === '"') {
          if (text.charAt(i + 1) === '"') { cell += '"'; i++; }
          else inQ = false;
        } else cell += ch;
      } else {
        if (ch === '"' && cell === '') { inQ = true; }
        else if (ch === delim) { row.push(cell); cell = ''; }
        else if (ch === '\r') {
          if (text.charAt(i + 1) === '\n') i++;
          row.push(cell); cell = '';
          rows.push(row); row = [];
        } else if (ch === '\n') {
          row.push(cell); cell = '';
          rows.push(row); row = [];
        } else cell += ch;
      }
    }
    if (cell !== '' || row.length) { row.push(cell); rows.push(row); }
    /* 去掉全空行 */
    var out = [];
    for (i = 0; i < rows.length; i++) {
      var r = rows[i], any = false;
      for (var j = 0; j < r.length; j++) if (trimStr(r[j]) !== '') { any = true; break; }
      if (any) out.push(r);
    }
    return out;
  }

  function detectDelim(text, format) {
    if (format === 'tsv' || format === 'txt-tab') return '\t';
    if (format === 'csv') return ',';
    var firstLine = String(text).split(/\r?\n/)[0] || '';
    var tabs = (firstLine.match(/\t/g) || []).length;
    var commas = (firstLine.match(/,/g) || []).length;
    var semis = (firstLine.match(/;/g) || []).length;
    if (tabs > 0 && tabs >= commas) return '\t';
    if (commas > 0) return ',';
    if (semis > 0) return ';';
    return ',';
  }

  function rowsFromDelimited(text, delim, opts, errors) {
    opts = opts || {};
    var matrix = parseCSV(text, delim);
    if (!matrix.length) return [];
    var mapping = opts.mapping || null;
    var header = matrix[0];
    var hasHeader = opts.header !== false;
    var colMap = null;
    var start = 0;
    if (hasHeader) {
      /* 判断首行是否像表头：存在任意可识别的词目列或表头字段 */
      var lowerHeader = header.map(function (h) { return trimStr(h).toLowerCase(); });
      var known = {};
      var f, al, a, k;
      for (f in FIELD_ALIASES) {
        if (!hasOwn(FIELD_ALIASES, f)) continue;
        al = FIELD_ALIASES[f];
        for (k = 0; k < al.length; k++) known[String(al[k]).toLowerCase()] = true;
      }
      var looksHeader = false;
      for (k = 0; k < lowerHeader.length; k++) if (known[lowerHeader[k]]) { looksHeader = true; break; }
      if (mapping) {
        for (f in mapping) if (hasOwn(mapping, f)) { looksHeader = true; break; }
      }
      if (looksHeader) {
        colMap = {};
        for (f = 0; f < CANONICAL.length; f++) {
          var field = CANONICAL[f];
          if (mapping && hasOwn(mapping, field)) {
            /* mapping 值可以是列名或列索引 */
            var mv = mapping[field];
            if (typeof mv === 'number') { colMap[field] = mv; continue; }
            var mi = lowerHeader.indexOf(String(mv).toLowerCase());
            if (mi >= 0) { colMap[field] = mi; continue; }
          }
          var al2 = FIELD_ALIASES[field] || [field];
          for (a = 0; a < al2.length && colMap[field] == null; a++) {
            var idx = lowerHeader.indexOf(String(al2[a]).toLowerCase());
            if (idx >= 0) colMap[field] = idx;
          }
          if (colMap[field] == null) {
            for (a = 0; a < al2.length && colMap[field] == null; a++) {
              var a2 = String(al2[a]).toLowerCase();
              if (a2.length < 2) continue;
              for (k = 0; k < lowerHeader.length; k++) {
                if (lowerHeader[k].indexOf(a2) >= 0) { colMap[field] = k; break; }
              }
            }
          }
        }
        start = 1;
      }
    }
    var rows = [];
    var j;
    for (j = start; j < matrix.length; j++) {
      var r = matrix[j];
      if (colMap) {
        var obj = {};
        for (var ff in colMap) {
          if (hasOwn(colMap, ff) && colMap[ff] != null) obj[ff] = r[colMap[ff]];
        }
        rows.push({ __row: j + 1, data: obj });
      } else {
        /* 无表头：按内置字段顺序 [word,pinyin,initial,category,desc,en,source,license,variants] */
        var obj2 = {};
        for (var c = 0; c < CANONICAL.length && c < r.length; c++) obj2[CANONICAL[c]] = r[c];
        rows.push({ __row: j + 1, data: obj2 });
      }
    }
    return rows;
  }

  function normalizeRow(raw, mapping) {
    /* raw 可能是对象、数组或字符串 */
    if (raw && typeof raw === 'object') {
      if (Array.isArray(raw)) {
        var e = {};
        for (var i = 0; i < CANONICAL.length && i < raw.length; i++) e[CANONICAL[i]] = raw[i];
        return e;
      }
      if (raw.__row != null && raw.data && typeof raw.data === 'object') {
        /* 已带 row 标记的行数据：已是规范对象 */
        return raw.data;
      }
      var out = {};
      var mappingObj = (mapping && !raw.__isArrayMapping) ? mapping : null;
      var f, k;
      for (f = 0; f < CANONICAL.length; f++) {
        var field = CANONICAL[f];
        var key = findKeyInObject(raw, field, mappingObj);
        if (key != null) out[field] = raw[key];
      }
      /* 若映射值直接用了规范字段名（如 {word:'名称'} 后被转换） */
      return out;
    }
    if (typeof raw === 'string') return { word: raw };
    return {};
  }

  function coerceEntry(o, opts) {
    var word = cleanWord(o.word);
    if (!word) return { error: '词目为空' };
    if (word.length > 80) return { error: '词目过长（>80 字符）' };
    var pinyin = cleanPinyin(o.pinyin);
    var initial = trimStr(o.initial).toUpperCase();
    if (!initial && pinyin) {
      var ps = pinyinInitials(pinyin);
      initial = ps ? capitalize(ps.charAt(0)) : '#';
    }
    if (initial && initial.length > 2) initial = initial.slice(0, 2);
    if (!initial) initial = '#';
    var cat = cleanCategory(o.category);
    var source = trimStr(o.source) || (opts && opts.source) || '用户导入';
    var lic = trimStr(o.license) || (opts && opts.license) || '';
    var variants = o.variants != null && o.variants !== '' ? (Number(o.variants) || 1) : 1;
    return {
      word: word, pinyin: pinyin, initial: initial, category: cat,
      desc: trimStr(o.desc), en: trimStr(o.en), source: source, license: lic,
      variants: variants, origin: 'import'
    };
  }

  function importData(data, opts) {
    opts = opts || {};
    var mode = { added: 0, updated: 0, skipped: 0 };
    var errors = [];
    var errTotal = 0;
    function pushErr(row, msg) {
      errTotal++;
      if (errors.length < 50) errors.push({ row: row, error: msg });
    }
    if (data == null) return { ok: false, added: 0, updated: 0, skipped: 0, errors: [{ row: 0, error: '数据为空' }], total: countWords() };
    var format = String(opts.format || 'auto').toLowerCase();
    var text = null;
    var rows = null;
    var raw = data;
    if (typeof data === 'string') {
      text = data.replace(/^﻿/, '');
      var t = trimStr(text);
      if (!t) return { ok: false, added: 0, updated: 0, skipped: 0, errors: [{ row: 0, error: '数据为空' }], total: countWords() };
      var first = t.charAt(0);
      if (first === '[' || first === '{') {
        if (format === 'auto') format = 'json';
        var parsed;
        try { parsed = JSON.parse(t); } catch (e) { return { ok: false, added: 0, updated: 0, skipped: 0, errors: [{ row: 0, error: 'JSON 解析失败：' + errText(e) }], total: countWords() }; }
        raw = parsed;
      } else {
        if (format === 'auto' || format === 'json') format = 'delimited';
        var delim = detectDelim(text, format);
        var mapErrors = [];
        /* 尝试有表头解析 */
        var hdrRows = rowsFromDelimited(text, delim, opts, mapErrors);
        rows = hdrRows;
        format = 'delimited';
      }
    }
    if (format === 'json' || (rows == null && typeof raw !== 'string')) {
      var arr = raw;
      if (raw && !Array.isArray(raw) && typeof raw === 'object') {
        if (Array.isArray(raw.words)) arr = raw.words;
        else if (Array.isArray(raw.entries)) arr = raw.entries;
        else if (Array.isArray(raw.data)) arr = raw.data;
        else if (Array.isArray(raw.items)) arr = raw.items;
        else arr = [raw];
      }
      if (!Array.isArray(arr)) return { ok: false, added: 0, updated: 0, skipped: 0, errors: [{ row: 0, error: 'JSON 结构不支持（需要数组或 {words:[...]}）' }], total: countWords() };
      /* 若整体是内置格式 {fields:..., words:[[...]]}，按 fields 映射 */
      var jsonMapping = null;
      if (raw && !Array.isArray(raw) && Array.isArray(raw.fields) && Array.isArray(raw.words)) {
        jsonMapping = {};
        for (var fi = 0; fi < raw.fields.length; fi++) jsonMapping[raw.fields[fi]] = fi;
      }
      rows = [];
      for (var ri = 0; ri < arr.length; ri++) {
        var item = arr[ri];
        var obj = {};
        if (jsonMapping && Array.isArray(item)) {
          for (var cf in jsonMapping) if (hasOwn(jsonMapping, cf)) obj[cf] = item[jsonMapping[cf]];
        } else if (Array.isArray(item)) {
          for (var ci = 0; ci < CANONICAL.length && ci < item.length; ci++) obj[CANONICAL[ci]] = item[ci];
        } else if (item && typeof item === 'object') {
          obj = normalizeRow(item, opts.mapping);
        } else if (typeof item === 'string') {
          obj = { word: item };
        }
        rows.push({ __row: ri + 1, data: obj });
      }
      format = 'json';
    }
    if (!rows || !rows.length) return { ok: false, added: 0, updated: 0, skipped: 0, errors: [{ row: 0, error: '没有可导入的数据行' }], total: countWords() };

    if (opts.mode === 'replace') {
      store = {}; order = []; norm = {}; idxInitial = {}; idxCategory = {};
      builtinCount = 0;
      officialFull = false;
    }
    var mappingForObjects = opts.mapping || null;
    var i;
    for (i = 0; i < rows.length; i++) {
      var row = rows[i];
      var rowData = row && row.data && typeof row.data === 'object' ? row.data : row;
      /* 如果行是原始对象且尚未按映射抽取，则抽取一次 */
      var isCanonical = rowData && (hasOwn(rowData, 'word') || hasOwn(rowData, '词目') || hasOwn(rowData, '词语') || hasOwn(rowData, '词') || hasOwn(rowData, 'gloss'));
      var o;
      if (Array.isArray(rowData)) {
        o = normalizeRow(rowData, mappingForObjects);
      } else if (row && row.__row != null && row.data && typeof row.data === 'object') {
        o = row.data;
        /* 若为无表头 CSV，data 已是规范字段；若为有表头映射，也已按规范字段构造 */
        if (o.word == null) {
          /* 兜底：尝试再次按别名抽取 */
          o = normalizeRow(o, mappingForObjects);
        }
      } else {
        o = normalizeRow(row, mappingForObjects);
      }
      void isCanonical;
      var e;
      try { e = coerceEntry(o || {}, opts); } catch (ex) { e = { error: errText(ex) }; }
      if (e.error) { pushErr((row && row.__row) || (i + 1), e.error); continue; }
      try {
        addOrUpdate(e, mode);
      } catch (ex2) {
        pushErr((row && row.__row) || (i + 1), '写入失败：' + errText(ex2));
      }
    }
    importedCount += mode.added + mode.updated;
    lastUpdatedAt = Date.now();
    if (mode.added + mode.updated + mode.skipped > 0) {
      registerSource({
        id: opts.sourceId || opts.source || 'user-import',
        name: opts.source || '用户导入词表',
        url: opts.sourceUrl || '',
        license: opts.license || '',
        count: mode.added + mode.updated
      });
    }
    if (opts.official === true && countWords() >= OFFICIAL_TOTAL) officialFull = true;
    if (opts.source && !opts.license) {
      /* 保持来源许可记录真实：未声明则留空 */
    }
    return {
      ok: errTotal === 0 || (mode.added + mode.updated) > 0,
      added: mode.added, updated: mode.updated, skipped: mode.skipped,
      errors: errors, errorCount: errTotal, total: countWords(), format: format, mode: opts.mode === 'replace' ? 'replace' : 'merge'
    };
  }

  /* ================================================================== */
  /* 导出：JSON / CSV / TSV                                              */
  /* ================================================================== */
  function csvCell(v) {
    var s = v == null ? '' : String(v);
    if (/[",\r\n]/.test(s)) return '"' + s.replace(/"/g, '""') + '"';
    return s;
  }
  function exportData(format) {
    format = String(format || 'json').toLowerCase();
    var i, e, rows = [];
    for (i = 0; i < order.length; i++) { e = store[order[i]]; if (e) rows.push(publicEntry(e)); }
    if (format === 'csv' || format === 'tsv') {
      var delim = format === 'tsv' ? '\t' : ',';
      var header = ['word', 'pinyin', 'initial', 'category', 'desc', 'en', 'source', 'license', 'variants'];
      var lines = [header.join(delim)];
      for (i = 0; i < rows.length; i++) {
        var r = rows[i];
        var arr = [r.word, r.pinyin, r.initial, r.category, r.desc, r.en, r.source, r.license, r.variants];
        for (var j = 0; j < arr.length; j++) arr[j] = csvCell(arr[j]);
        if (format === 'tsv') {
          /* TSV 中也把制表符/换行转义为空格，避免破坏列 */
          for (var k = 0; k < arr.length; k++) arr[k] = arr[k].replace(/[\t\r\n]+/g, ' ');
        }
        lines.push(arr.join(delim));
      }
      return lines.join('\n') + '\n';
    }
    return JSON.stringify({
      version: VERSION,
      kind: 'xz_sign_dictionary',
      exportedAt: new Date().toISOString(),
      count: rows.length,
      entries: rows
    }, null, 2);
  }

  /* ================================================================== */
  /* 统计                                                               */
  /* ================================================================== */
  function stats() {
    var cats = {}, i, e;
    for (i = 0; i < order.length; i++) {
      e = store[order[i]];
      var c = e.category || DEFAULT_CATEGORY;
      cats[c] = (cats[c] || 0) + 1;
    }
    var withPinyin = 0, withDesc = 0;
    for (i = 0; i < order.length; i++) {
      e = store[order[i]];
      if (e.pinyin) withPinyin++;
      if (e.desc) withDesc++;
    }
    var srcs = [];
    for (i = 0; i < sourceList.length; i++) {
      var s = sourceList[i];
      srcs.push({ id: s.id, name: s.name, url: s.url, license: s.license, count: s.count, usage: s.usage });
    }
    var n = order.length;
    var note;
    if (officialFull) note = '已导入/内置覆盖官方全量（当前 ' + n + ' 词 ≥ 官方 ' + OFFICIAL_TOTAL + ' 词，由调用方声明 official:true）';
    else note = '公开可得子集：内置 ' + builtinCount + ' 词（官方《国家通用手语词典》2019 共 ' + OFFICIAL_TOTAL + ' 词），当前共 ' + n + ' 词；非官方授权完整版，可导入授权完整词表（importData，JSON/CSV/TSV）。';
    return {
      version: VERSION,
      count: n,
      builtinCount: builtinCount,
      importedCount: importedCount,
      withPinyin: withPinyin,
      withDesc: withDesc,
      withInitial: n - (idxInitial['#'] ? idxInitial['#'].length : 0),
      categories: cats,
      sources: srcs,
      isComplete: officialFull,
      officialTotal: OFFICIAL_TOTAL,
      note: note,
      updatedAt: lastUpdatedAt
    };
  }

  /* ================================================================== */
  /* 初始化                                                              */
  /* ================================================================== */
  loadBuiltin();

  var api = {
    version: VERSION,
    officialTotal: OFFICIAL_TOTAL,
    list: list,
    search: search,
    get: get,
    categories: categories,
    importData: importData,
    exportData: exportData,
    stats: stats,
    onReady: function (cb) { if (typeof cb === 'function') try { cb(api); } catch (e) {} return api; },
    load: function (cb) { if (typeof cb === 'function') try { cb(null, api); } catch (e) {} return api; },
    _normalizePinyin: normalizePinyin,
    _pinyinInitials: pinyinInitials
  };
  Object.defineProperty(api, 'count', { get: function () { return order.length; }, enumerable: true });
  Object.defineProperty(api, 'isComplete', { get: function () { return officialFull; }, enumerable: true });
  Object.defineProperty(api, 'ready', { get: function () { return true; }, enumerable: true });
  return api;
});
