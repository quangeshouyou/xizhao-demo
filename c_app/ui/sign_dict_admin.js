/* sign_dict_admin.js - 犀照「手语词典管理：导入 / 校验 / 导出」前端面板
 * 挂载：案件详情 → window.XzSignDictAdmin.attachCaseDetail(box, caseId)（caseId 忽略，词典管理非案件专属）
 *       或独立面板 → window.XzSignDictAdmin.attachPanel(box)
 * 依赖：sign_dictionary_data.js + sign_dictionary.js（window.XZSignDictionary；Node 下 require('./sign_dictionary.js')）
 *       importData(data, opts) 真实合并：
 *         opts: { format:'json', mode:'merge'|'replace', source, license, sourceId }
 *         返回: { ok, added, updated, skipped, errors:[{row,error}], errorCount, total, format, mode }
 *         注意：引擎本身不落盘 localStorage，本面板用唯一 key 保存 overlay 并在初始化时真实回放。
 * 安全：所有文本一律 textContent 渲染，不使用 innerHTML；ES5 / IIFE；纯前端，无网络、无新依赖。
 * 纯逻辑：parseImportText / validateEntries / splitCsvLine / toCsv / toJson / checkPinyin 等挂 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzSignDictAdmin && G.XzSignDictAdmin._core && G.XzSignDictAdmin.attachCaseDetail) {
    if (typeof module !== 'undefined' && module.exports) module.exports = G.XzSignDictAdmin;
    return;
  }

  var STYLE_ID = 'xzSignDictAdminStyle';
  var OVERLAY_KEY = 'xz_sd_admin_overlay_v1';
  var MAX_WORD = 32;
  var MAX_ISSUES = 200;
  var injected = false;
  var replayedFor = null;
  var replayInfo = null;

  /* ================================================================== */
  /* 基础工具                                                            */
  /* ================================================================== */
  function hasOwn(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }
  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(v) { return str(v).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function errText(e) { return String((e && e.message) ? e.message : e); }
  function pad2(n) { return n < 10 ? '0' + n : '' + n; }

  function getDict() {
    if (G.XZSignDictionary) return G.XZSignDictionary;
    if (typeof require === 'function') {
      try { return require('./sign_dictionary.js'); } catch (e) {}
    }
    return null;
  }

  /* ================================================================== */
  /* 拼音与文本校验                                                      */
  /* ================================================================== */
  var TONE_MAP = {
    'ā': 'a', 'á': 'a', 'ǎ': 'a', 'à': 'a', 'ē': 'e', 'é': 'e', 'ě': 'e', 'è': 'e',
    'ī': 'i', 'í': 'i', 'ǐ': 'i', 'ì': 'i', 'ō': 'o', 'ó': 'o', 'ǒ': 'o', 'ò': 'o',
    'ū': 'u', 'ú': 'u', 'ǔ': 'u', 'ù': 'u', 'ǖ': 'v', 'ǘ': 'v', 'ǚ': 'v', 'ǜ': 'v',
    'ü': 'v', 'ń': 'n', 'ň': 'n', 'ǹ': 'n', 'ḿ': 'm', 'ê': 'e'
  };
  var TONE_ONLY = 'āáǎàēéěèīíǐìōóǒòūúǔùǖǘǚǜńňǹḿê';

  /* 词目归一：全角空格→空格、压缩空白、去首尾、小写 */
  function normWord(w) {
    return str(w).replace(/　/g, ' ').replace(/\s+/g, ' ').replace(/^\s+|\s+$/g, '').toLowerCase();
  }
  /* 重复判定 key：再去除全部空白 */
  function dupKey(w) { return normWord(w).replace(/\s+/g, ''); }

  function isGarbled(s) {
    s = str(s);
    if (/[\uFFFD\uE000-\uF8FF]/.test(s)) return true;
    if (/[\u0000-\u0008\u000B\u000C\u000E-\u001F\u007F]/.test(s)) return true;
    if (/[\r\n\t]/.test(s)) return true;
    return false;
  }

  /* 拼音规范化文本（保留声调字符，分隔符统一为空格） */
  function cleanPyText(s) {
    s = str(s).toLowerCase();
    s = s.replace(/[’·\-]+/g, ' ').replace(/\s+/g, ' ').replace(/^\s+|\s+$/g, '');
    return s;
  }
  /* 拼音去声调去分隔符 → 纯字母（ü→v） */
  function normalizePinyinPlain(py) {
    var s = str(py).toLowerCase();
    var out = '', i, ch;
    for (i = 0; i < s.length; i++) {
      ch = s.charAt(i);
      if (TONE_MAP[ch]) ch = TONE_MAP[ch];
      if (ch >= 'a' && ch <= 'z') out += ch;
    }
    return out;
  }

  /* 校验拼音字符合法性：仅允许 a-z、空格/分隔符、数字 0-9（声调数字/数字词目）、带调元音与 ü */
  function checkPinyin(py) {
    var raw = trim(py);
    if (!raw) return { ok: false, empty: true, normalized: '', plain: '', illegal: [], hasTone: false, error: '拼音为空' };
    var lower = raw.toLowerCase();
    var illegal = [], i, ch, hasLetter = false, hasTone = false;
    for (i = 0; i < lower.length; i++) {
      ch = lower.charAt(i);
      if (ch >= 'a' && ch <= 'z') { hasLetter = true; continue; }
      if (ch === ' ' || ch === '\t' || ch === "'" || ch === '-' || ch === '·' || ch === '’') continue;
      if (ch >= '0' && ch <= '9') continue;
      if (TONE_ONLY.indexOf(ch) >= 0) { hasLetter = true; hasTone = true; continue; }
      if (ch === 'ü') { hasLetter = true; continue; }
      if (illegal.indexOf(ch) < 0) illegal.push(ch);
    }
    var hasDigit = /[0-9]/.test(lower);
    var res = {
      ok: illegal.length === 0 && (hasLetter || hasDigit),
      empty: false,
      normalized: cleanPyText(lower),
      plain: normalizePinyinPlain(lower),
      illegal: illegal,
      hasTone: hasTone,
      hasLetter: hasLetter
    };
    if (illegal.length) res.error = '拼音含非法字符：' + illegal.join(' ');
    else if (!hasLetter && !hasDigit) res.error = '拼音不含有效字母或数字';
    return res;
  }

  function pinyinInitials(py) {
    var parts = cleanPyText(py).split(/\s+/);
    var out = '', i;
    for (i = 0; i < parts.length; i++) {
      var p = parts[i];
      if (!p) continue;
      var c = p.charAt(0);
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    return out;
  }
  function computeInitial(py) {
    var s = pinyinInitials(py);
    return s ? s.charAt(0).toUpperCase() : '#';
  }

  /* ================================================================== */
  /* CSV / JSON 解析                                                     */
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

  /* 单行 CSV 拆分（支持引号、转义 ""、BOM 前缀）；不处理跨行引号，跨行请用 parseCsv */
  function splitCsvLine(line, delim) {
    delim = delim || ',';
    line = str(line);
    var out = [], cell = '', inQ = false, i = 0, n = line.length, ch;
    if (n && line.charCodeAt(0) === 0xFEFF) i = 1;
    for (; i < n; i++) {
      ch = line.charAt(i);
      if (inQ) {
        if (ch === '"') {
          if (line.charAt(i + 1) === '"') { cell += '"'; i++; }
          else inQ = false;
        } else cell += ch;
      } else {
        if (ch === '"' && cell === '') inQ = true;
        else if (ch === delim) { out.push(cell); cell = ''; }
        else cell += ch;
      }
    }
    out.push(cell);
    return out;
  }

  /* 完整 CSV 解析：支持引号内换行、转义引号、CRLF/LF、BOM；丢弃全空行 */
  function parseCsv(text, delim) {
    delim = delim || ',';
    text = str(text);
    var rows = [], row = [], cell = '', inQ = false, i = 0, n = text.length, ch;
    if (n && text.charCodeAt(0) === 0xFEFF) i = 1;
    for (; i < n; i++) {
      ch = text.charAt(i);
      if (inQ) {
        if (ch === '"') {
          if (text.charAt(i + 1) === '"') { cell += '"'; i++; }
          else inQ = false;
        } else cell += ch;
      } else {
        if (ch === '"' && cell === '') inQ = true;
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
    var out = [], j, k, r, any;
    for (j = 0; j < rows.length; j++) {
      r = rows[j]; any = false;
      for (k = 0; k < r.length; k++) if (trim(r[k]) !== '') { any = true; break; }
      if (any) out.push(r);
    }
    return out;
  }

  function detectDelim(text, format) {
    format = str(format || 'auto').toLowerCase();
    if (format === 'tsv' || format === 'txt-tab') return '\t';
    if (format === 'csv') return ',';
    var firstLine = str(text).split(/\r?\n/)[0] || '';
    if (firstLine.charCodeAt(0) === 0xFEFF) firstLine = firstLine.slice(1);
    var tabs = (firstLine.match(/\t/g) || []).length;
    var commas = (firstLine.match(/,/g) || []).length;
    var semis = (firstLine.match(/;/g) || []).length;
    if (tabs > 0 && tabs >= commas && tabs >= semis) return '\t';
    if (commas > 0 && commas >= semis) return ',';
    if (semis > 0) return ';';
    return ',';
  }

  function findKeyInObj(obj, field) {
    if (hasOwn(obj, field)) return field;
    var al = FIELD_ALIASES[field] || [field];
    var keys = Object.keys(obj);
    var i, j, a, k;
    for (i = 0; i < al.length; i++) {
      a = String(al[i]).toLowerCase();
      for (j = 0; j < keys.length; j++) {
        if (String(keys[j]).toLowerCase() === a) return keys[j];
      }
    }
    for (i = 0; i < al.length; i++) {
      a = String(al[i]).toLowerCase();
      if (a.length < 3) continue;
      for (j = 0; j < keys.length; j++) {
        k = String(keys[j]).toLowerCase();
        if (k.charAt(0) === '_') continue;
        if (k.indexOf(a) >= 0) return keys[j];
      }
    }
    return null;
  }

  /* 原始对象 → 规范字段对象（别名映射） */
  function mapFields(raw) {
    var out = {};
    if (!raw || typeof raw !== 'object' || isArr(raw)) return out;
    for (var i = 0; i < CANONICAL.length; i++) {
      var f = CANONICAL[i];
      var k = findKeyInObj(raw, f);
      if (k != null) out[f] = raw[k];
    }
    return out;
  }

  function buildHeaderMap(header) {
    var lower = [];
    for (var h = 0; h < header.length; h++) lower.push(trim(header[h]).toLowerCase());
    var colMap = {}, usedBy = {};
    function assign(f, idx) {
      if (idx == null || idx < 0) return false;
      if (colMap[f] != null) return false;
      if (usedBy[idx] != null && usedBy[idx] !== f) return false;
      colMap[f] = idx;
      usedBy[idx] = f;
      return true;
    }
    var fi, f, al, a, idx, i;
    for (fi = 0; fi < CANONICAL.length; fi++) {
      f = CANONICAL[fi]; al = FIELD_ALIASES[f];
      for (a = 0; a < al.length; a++) {
        idx = lower.indexOf(String(al[a]).toLowerCase());
        if (idx >= 0) { assign(f, idx); if (colMap[f] != null) break; }
      }
    }
    for (fi = 0; fi < CANONICAL.length; fi++) {
      f = CANONICAL[fi];
      if (colMap[f] != null) continue;
      al = FIELD_ALIASES[f];
      for (a = 0; a < al.length && colMap[f] == null; a++) {
        var a2 = String(al[a]).toLowerCase();
        if (a2.length < 3) continue;
        for (i = 0; i < lower.length; i++) {
          if (lower[i] && usedBy[i] == null && lower[i].indexOf(a2) >= 0) { assign(f, i); break; }
        }
      }
    }
    return colMap;
  }

  /* 无表头按列推断：col0=word, col1=pinyin；col2 若像单字母首字母则认为是 initial 否则 category */
  function inferNoHeaderMap(firstRow) {
    var map = { word: 0 };
    if (!firstRow || firstRow.length < 2) return map;
    map.pinyin = 1;
    if (firstRow.length >= 3) {
      var c2 = trim(firstRow[2]);
      if (c2 === '' || /^[A-Za-z#$]$/.test(c2)) {
        map.initial = 2;
        if (firstRow.length >= 4) map.category = 3;
        if (firstRow.length >= 5) map.desc = 4;
        if (firstRow.length >= 6) map.en = 5;
        if (firstRow.length >= 7) map.source = 6;
        if (firstRow.length >= 8) map.license = 7;
        if (firstRow.length >= 9) map.variants = 8;
      } else {
        map.category = 2;
        if (firstRow.length >= 4) map.desc = 3;
        if (firstRow.length >= 5) map.en = 4;
        if (firstRow.length >= 6) map.source = 5;
        if (firstRow.length >= 7) map.license = 6;
        if (firstRow.length >= 8) map.variants = 7;
      }
    }
    return map;
  }

  function parseDelimitedText(text, delim, fmt) {
    var matrix = parseCsv(text, delim);
    var res = { ok: false, format: fmt || 'csv', entries: [], errors: [], total: 0, delim: delim };
    if (!matrix.length) { res.errors.push({ row: 0, error: '输入为空' }); return res; }
    var header = matrix[0];
    var hasHeader = false, ci, f, al, a, hc;
    for (ci = 0; ci < header.length && !hasHeader; ci++) {
      hc = trim(header[ci]).toLowerCase();
      if (!hc) continue;
      for (f in FIELD_ALIASES) {
        if (!hasOwn(FIELD_ALIASES, f)) continue;
        al = FIELD_ALIASES[f];
        for (a = 0; a < al.length; a++) {
          if (String(al[a]).toLowerCase() === hc) { hasHeader = true; break; }
        }
        if (hasHeader) break;
      }
    }
    var colMap, start;
    if (hasHeader) {
      colMap = buildHeaderMap(header);
      if (colMap.word == null) {
        res.errors.push({ row: 1, error: '表头缺少词目列（word / 词目）' });
        res.total = matrix.length - 1;
        return res;
      }
      start = 1;
    } else {
      colMap = inferNoHeaderMap(matrix[0]);
      start = 0;
    }
    var entries = [], j, r, obj, fld;
    for (j = start; j < matrix.length; j++) {
      r = matrix[j]; obj = {};
      for (fld in colMap) {
        if (hasOwn(colMap, fld) && colMap[fld] != null) obj[fld] = r[colMap[fld]] != null ? r[colMap[fld]] : '';
      }
      obj.__row = j + 1;
      entries.push(obj);
    }
    res.ok = true;
    res.header = hasHeader;
    res.columns = colMap;
    res.entries = entries;
    res.total = entries.length;
    return res;
  }

  function parseJsonText(text) {
    var parsed;
    try { parsed = JSON.parse(text); } catch (e) {
      return { ok: false, format: 'json', entries: [], errors: [{ row: 0, error: 'JSON 解析失败：' + errText(e) }], total: 0 };
    }
    var arr = null, fields = null;
    if (isArr(parsed)) arr = parsed;
    else if (parsed && typeof parsed === 'object') {
      if (isArr(parsed.fields) && isArr(parsed.words)) { fields = parsed.fields; arr = parsed.words; }
      else if (isArr(parsed.words)) arr = parsed.words;
      else if (isArr(parsed.entries)) arr = parsed.entries;
      else if (isArr(parsed.data)) arr = parsed.data;
      else if (isArr(parsed.items)) arr = parsed.items;
      else arr = [parsed];
    } else {
      return { ok: false, format: 'json', entries: [], errors: [{ row: 0, error: 'JSON 结构不支持（需要数组或 {words:[...]}）' }], total: 0 };
    }
    var entries = [], errors = [], i, item, obj, fi, ci;
    for (i = 0; i < arr.length; i++) {
      item = arr[i];
      if (typeof item === 'string') obj = { word: item };
      else if (isArr(item)) {
        obj = {};
        if (fields) {
          for (fi = 0; fi < fields.length; fi++) obj[fields[fi]] = item[fi];
          obj = mapFields(obj);
        } else {
          for (ci = 0; ci < CANONICAL.length && ci < item.length; ci++) obj[CANONICAL[ci]] = item[ci];
        }
      } else if (item && typeof item === 'object') obj = mapFields(item);
      else { errors.push({ row: i + 1, error: '条目类型不支持（需字符串、对象或数组）' }); continue; }
      obj.__row = i + 1;
      entries.push(obj);
    }
    return { ok: true, format: 'json', entries: entries, errors: errors, total: arr.length };
  }

  /* 解析导入文本：JSON（数组 / {words}/{data}/{entries}/{items} / 单对象）或 CSV/TSV/TXT */
  function parseImportText(text, format) {
    text = str(text);
    if (text.charCodeAt(0) === 0xFEFF) text = text.slice(1);
    format = str(format || 'auto').toLowerCase();
    var t = trim(text);
    if (!t) return { ok: false, format: '', entries: [], errors: [{ row: 0, error: '输入为空' }], total: 0 };
    var res;
    if (format === 'json') res = parseJsonText(t);
    else if (format === 'tsv' || format === 'txt-tab') res = parseDelimitedText(text, '\t', 'tsv');
    else if (format === 'csv') res = parseDelimitedText(text, detectDelim(text, 'csv'), 'csv');
    else if (format === 'txt') {
      var d0 = detectDelim(text, 'auto');
      res = parseDelimitedText(text, d0, d0 === '\t' ? 'tsv' : 'txt');
    } else {
      var c0 = t.charAt(0);
      if (c0 === '[' || c0 === '{') res = parseJsonText(t);
      else {
        var d1 = detectDelim(text, 'auto');
        res = parseDelimitedText(text, d1, d1 === '\t' ? 'tsv' : 'csv');
      }
    }
    if (res.ok && !res.entries.length && !res.errors.length) {
      res.ok = false;
      res.errors.push({ row: 0, error: '词表为空（0 条）' });
    }
    return res;
  }

  /* ================================================================== */
  /* 校验                                                                */
  /* ================================================================== */
  var ISSUE_LABEL = {
    word_empty: '词目为空', word_type: '词目类型非法', word_too_long: '词目过长',
    word_garbled: '乱码/控制字符', word_whitespace: '词目含空白', word_trimmed: '首尾空白已去除',
    missing_pinyin: '缺少拼音', pinyin_illegal: '拼音非法字符', pinyin_type: '拼音类型非法',
    category_type: '分类类型异常', variants_invalid: '变体数异常', initial_long: '首字母过长',
    duplicate_batch: '批内重复', duplicate_existing: '与现有词典重复',
    alphabet_missing: '指语字母缺失', invalid_type: '条目类型不支持', field_type: '字段类型异常'
  };
  function issueLabel(t) { return ISSUE_LABEL[t] || str(t); }

  function buildExistingSet(existingWords) {
    var set = {};
    if (!existingWords) return set;
    var arr = [];
    if (isArr(existingWords)) arr = existingWords;
    else if (typeof existingWords === 'string') arr = [existingWords];
    else if (typeof existingWords === 'object') {
      if (typeof existingWords.forEach === 'function' && typeof existingWords.has === 'function' && typeof existingWords.add === 'function') {
        existingWords.forEach(function (w) { arr.push(w); });
      } else if (typeof existingWords.length === 'number') {
        for (var i = 0; i < existingWords.length; i++) arr.push(existingWords[i]);
      } else {
        for (var k in existingWords) if (hasOwn(existingWords, k)) arr.push(existingWords[k] === true ? k : existingWords[k]);
      }
    }
    for (var j = 0; j < arr.length; j++) {
      var x = arr[j];
      var w = (x && typeof x === 'object') ? (x.word != null ? x.word : '') : x;
      var key = dupKey(w);
      if (key) set[key] = true;
    }
    return set;
  }

  function existingKeys(dict) {
    var arr = [];
    if (!dict) return arr;
    try {
      var all = dict.list({ all: true });
      for (var i = 0; i < all.length; i++) if (all[i] && all[i].word) arr.push(all[i].word);
    } catch (e) {}
    return arr;
  }

  /* 批量校验条目：
   * entries: [{word,pinyin?,initial?,category?,desc?,en?,source?,license?,variants?,__row?}] 或字符串
   * existingWords: 现有词典词目（数组/对象/Set），用于重复提示；覆盖模式传 []
   * 返回 { total, validCount, invalidCount, duplicateCount, duplicateBatch, duplicateExisting,
   *        importableCount, importable, invalid, duplicates, issues(≤200), issuesTotal, stats }
   */
  function validateEntries(entries, existingWords, opts) {
    opts = opts || {};
    var maxLen = opts.maxWordLength != null ? Number(opts.maxWordLength) : MAX_WORD;
    var existing = buildExistingSet(existingWords);
    var arr = isArr(entries) ? entries : (entries && typeof entries === 'object' ? [entries] : []);
    var valid = [], invalid = [], duplicates = [], issues = [];
    var issuesTotal = 0, warningCount = 0;
    var seenBatch = {};
    var stats = { total: arr.length, valid: 0, invalid: 0, duplicateBatch: 0, duplicateExisting: 0, warnings: 0, byType: {} };

    function addIssue(row, word, type, detail, severity) {
      issuesTotal++;
      if (severity !== 'err') warningCount++;
      stats.byType[type] = (stats.byType[type] || 0) + 1;
      if (issues.length < MAX_ISSUES) {
        issues.push({ row: row, word: word, type: type, detail: detail, severity: severity });
      }
    }

    function reject(row, word, type, reason) {
      invalid.push({ row: row, word: clip(word, 40), reason: reason });
      addIssue(row, clip(word, 40), type, reason, 'err');
    }

    for (var i = 0; i < arr.length; i++) {
      var item = arr[i];
      var row = (item && typeof item === 'object' && item.__row != null) ? item.__row : (i + 1);
      var raw;
      if (typeof item === 'string') raw = { word: item };
      else if (item && typeof item === 'object' && !isArr(item)) raw = mapFields(item);
      else { reject(row, '', 'invalid_type', '条目应为对象或字符串'); continue; }

      var wordRaw = raw.word;
      if (wordRaw == null || (typeof wordRaw === 'string' && trim(wordRaw) === '')) {
        reject(row, '', 'word_empty', '词目为空');
        continue;
      }
      if (typeof wordRaw !== 'string') {
        reject(row, '', 'word_type', '词目类型非法（应为文本）');
        continue;
      }
      var word = trim(wordRaw).replace(/　/g, ' ').replace(/[ \t]+/g, ' ');
      if (!word) { reject(row, '', 'word_empty', '词目为空'); continue; }
      if (word.length > maxLen) { reject(row, word, 'word_too_long', '词目过长（' + word.length + ' > ' + maxLen + ' 字符）'); continue; }
      if (isGarbled(wordRaw)) { reject(row, clip(word, 20), 'word_garbled', '词目疑似乱码或含控制字符/换行'); continue; }
      if (word !== trim(wordRaw)) addIssue(row, word, 'word_trimmed', '首尾空白已去除', 'warn');
      if (/\s/.test(word)) addIssue(row, word, 'word_whitespace', '词目含空白字符', 'warn');

      /* 拼音 */
      var pinyinRaw = raw.pinyin;
      if (pinyinRaw != null && typeof pinyinRaw !== 'string') {
        if (typeof pinyinRaw === 'object') { reject(row, word, 'pinyin_type', '拼音类型非法（应为文本）'); continue; }
        pinyinRaw = String(pinyinRaw);
      }
      var pyCheck = checkPinyin(pinyinRaw);
      if (pyCheck.empty) {
        addIssue(row, word, 'missing_pinyin', '缺少拼音，无法拼音检索/指语回退', 'warn');
      } else if (!pyCheck.ok) {
        reject(row, word, 'pinyin_illegal', pyCheck.error || '拼音含非法字符');
        continue;
      }

      /* 分类 */
      var categoryRaw = raw.category;
      if (categoryRaw != null && typeof categoryRaw !== 'string') {
        if (typeof categoryRaw === 'object') { reject(row, word, 'category_type', '分类类型非法（应为文本）'); continue; }
        categoryRaw = String(categoryRaw);
        addIssue(row, word, 'category_type', '分类不是文本，已转文本', 'warn');
      }
      var category = trim(categoryRaw) || '其他';

      /* 变体数 */
      var variantsRaw = raw.variants;
      var variants = 1;
      if (variantsRaw != null && trim(String(variantsRaw)) !== '') {
        var vn = Number(variantsRaw);
        if (!isFinite(vn) || vn < 1) {
          addIssue(row, word, 'variants_invalid', '变体数不是有效正数，按 1 处理', 'warn');
          variants = 1;
        } else variants = Math.floor(vn);
      }

      /* 首字母 */
      var initial = trim(raw.initial).toUpperCase();
      if (initial.length > 2) {
        addIssue(row, word, 'initial_long', '首字母超过 2 字符，已截断', 'warn');
        initial = initial.slice(0, 2);
      }
      if (!initial) initial = computeInitial(pyCheck.normalized);

      /* 重复：批内 + 现有词典 */
      var dk = dupKey(word);
      if (hasOwn(seenBatch, dk)) {
        stats.duplicateBatch++;
        duplicates.push({ row: row, word: word, where: 'batch', dupOfRow: seenBatch[dk] });
        addIssue(row, word, 'duplicate_batch', '与本批第 ' + seenBatch[dk] + ' 行重复，已忽略', 'warn');
        continue;
      }
      seenBatch[dk] = row;

      var dupExisting = hasOwn(existing, dk);
      if (dupExisting) {
        stats.duplicateExisting++;
        duplicates.push({ row: row, word: word, where: 'existing' });
        addIssue(row, word, 'duplicate_existing', '与现有词典词条重复（合并时更新/跳过）', 'info');
      }

      var entry = {
        __row: row,
        word: word,
        pinyin: pyCheck.empty ? '' : pyCheck.normalized,
        initial: initial,
        category: category,
        desc: trim(raw.desc),
        en: trim(raw.en),
        source: trim(raw.source) || trim(opts.source),
        license: trim(raw.license) || trim(opts.license),
        variants: variants
      };
      if (dupExisting) entry.dupExisting = true;
      valid.push(entry);
    }

    stats.valid = valid.length;
    stats.invalid = invalid.length;
    stats.duplicates = stats.duplicateBatch + stats.duplicateExisting;
    stats.importable = valid.length;
    stats.warnings = warningCount;
    return {
      total: arr.length,
      validCount: valid.length,
      invalidCount: invalid.length,
      duplicateCount: stats.duplicateBatch + stats.duplicateExisting,
      duplicateBatch: stats.duplicateBatch,
      duplicateExisting: stats.duplicateExisting,
      importableCount: valid.length,
      importable: valid,
      valid: valid,
      invalid: invalid,
      duplicates: duplicates,
      issues: issues,
      issuesTotal: issuesTotal,
      stats: stats
    };
  }

  /* ================================================================== */
  /* 指语字母覆盖                                                        */
  /* ================================================================== */
  function collectAlphabet(payload) {
    var letters = {};
    function addFrom(x) {
      if (x == null || typeof x === 'function') return;
      var i, ch, c;
      if (typeof x === 'string') { x = x.split(''); }
      if (isArr(x)) {
        for (i = 0; i < x.length; i++) {
          var it = x[i];
          if (typeof it === 'string') {
            ch = it.charAt(0);
            if (ch && /[a-zA-Z]/.test(ch)) letters[ch.toLowerCase()] = true;
          } else if (it && typeof it === 'object') {
            var l = it.letter || it.char || it.key || it.id || it.name;
            if (l) {
              c = String(l).charAt(0);
              if (c && /[a-zA-Z]/.test(c)) letters[c.toLowerCase()] = true;
            }
          }
        }
      } else if (typeof x === 'object') {
        if (isArr(x.alphabet)) addFrom(x.alphabet);
        else if (isArr(x.letters)) addFrom(x.letters);
        else if (isArr(x.chars)) addFrom(x.chars);
        else if (x.letters && typeof x.letters === 'object') addFrom(x.letters);
        else if (x.data && typeof x.data === 'object') addFrom(x.data);
        else {
          for (var k in x) {
            if (!hasOwn(x, k)) continue;
            if (/^[a-zA-Z]$/.test(k)) letters[k.toLowerCase()] = true;
          }
        }
      }
    }
    addFrom(payload);
    var out = [];
    for (var kk in letters) if (hasOwn(letters, kk) && /^[a-z]$/.test(kk)) out.push(kk);
    out.sort();
    return out;
  }

  /* 查找可选指语字母表；当前项目未提供时明确返回 available:false */
  function findAlphabet(dict) {
    var cands = [];
    function push(name, v) { if (v != null) cands.push({ name: name, value: v }); }
    push('XZ_FINGERSPELL_ALPHABET', G.XZ_FINGERSPELL_ALPHABET);
    push('XZSignFingerspellData', G.XZSignFingerspellData);
    push('XZSignFingerspell', G.XZSignFingerspell);
    if (dict) {
      push('XZSignDictionary.fingerspellAlphabet', dict.fingerspellAlphabet);
      push('XZSignDictionary.alphabet', dict.alphabet);
      push('XZSignDictionary._alphabet', dict._alphabet);
      push('XZSignDictionary._fingerspell', dict._fingerspell);
    }
    if (typeof require === 'function') {
      try { push('sign_fingerspell_data.js', require('./sign_fingerspell_data.js')); } catch (e) {}
    }
    for (var i = 0; i < cands.length; i++) {
      var letters = collectAlphabet(cands[i].value);
      if (letters.length) return { available: true, letters: letters, source: cands[i].name };
    }
    return {
      available: false,
      letters: [],
      source: '',
      reason: '未发现指语字母表数据（XZSignDictionary 未暴露字母表，且无 sign_fingerspell_data.js），无法校验指语字母覆盖'
    };
  }

  function checkAlphabetCoverage(entries, dict, alphabetOverride) {
    var alpha;
    if (alphabetOverride) {
      if (isArr(alphabetOverride)) {
        var ls = collectAlphabet(alphabetOverride);
        alpha = { available: ls.length > 0, letters: ls, source: '调用方传入' };
      } else alpha = alphabetOverride;
    } else alpha = findAlphabet(dict);
    if (!alpha || !alpha.available) {
      return { available: false, reason: (alpha && alpha.reason) || '无指语字母表数据，无法校验', missingLetters: [], missingWordCount: 0, missingWords: [], checked: 0 };
    }
    var have = {}, i, j;
    for (i = 0; i < alpha.letters.length; i++) have[String(alpha.letters[i]).toLowerCase()] = true;
    var missing = {}, missingWords = [], checked = 0;
    var arr = isArr(entries) ? entries : [];
    for (i = 0; i < arr.length; i++) {
      var e = arr[i];
      var word = (e && typeof e === 'object') ? e.word : String(e);
      var py = (e && typeof e === 'object') ? e.pinyin : '';
      if (!py) continue;
      checked++;
      var plain = normalizePinyinPlain(py);
      var wordMissing = false;
      for (j = 0; j < plain.length; j++) {
        var ch = plain.charAt(j);
        if (!have[ch]) { missing[ch] = true; wordMissing = true; }
      }
      if (wordMissing && missingWords.length < MAX_ISSUES) missingWords.push(word);
    }
    var ml = [];
    for (var k in missing) if (hasOwn(missing, k)) ml.push(k);
    ml.sort();
    return {
      available: true,
      source: alpha.source || '',
      alphabetSize: alpha.letters.length,
      missingLetters: ml,
      missingWordCount: missingWords.length,
      missingWords: missingWords,
      checked: checked
    };
  }

  /* 校验当前词典（真实读取 dict.list({all:true})） */
  function analyzeDictionary(dict, opts) {
    opts = opts || {};
    dict = dict || getDict();
    if (!dict) return { ok: false, error: '词典未加载（XZSignDictionary 不存在）', issues: [], issuesTotal: 0, stats: { byType: {}, warnings: 0 }, summary: {}, alphabet: { available: false, reason: '词典未加载' } };
    var list;
    try { list = dict.list({ all: true }); } catch (e) {
      return { ok: false, error: '读取词典失败：' + errText(e), issues: [], issuesTotal: 0, stats: { byType: {}, warnings: 0 }, summary: {}, alphabet: { available: false, reason: '读取失败' } };
    }
    var entries = [], withPinyin = 0, i, p;
    for (i = 0; i < list.length; i++) {
      p = list[i];
      if (p && p.pinyin) withPinyin++;
      entries.push({
        __row: i + 1, word: p.word, pinyin: p.pinyin, initial: p.initial, category: p.category,
        desc: p.desc, en: p.en, source: p.source, license: p.license, variants: p.variants, origin: p.origin
      });
    }
    var report = validateEntries(entries, [], opts);
    var alphabet = checkAlphabetCoverage(report.importable, dict);
    var issues = report.issues.slice();
    var issuesTotal = report.issuesTotal;
    var byType = {};
    for (var bt in report.stats.byType) if (hasOwn(report.stats.byType, bt)) byType[bt] = report.stats.byType[bt];
    if (alphabet.available && alphabet.missingLetters.length) {
      issuesTotal++;
      byType.alphabet_missing = (byType.alphabet_missing || 0) + 1;
      if (issues.length < MAX_ISSUES) {
        issues.push({ row: 0, word: '', type: 'alphabet_missing', detail: '指语字母表缺少字母：' + alphabet.missingLetters.join(' '), severity: 'warn' });
      }
    }
    return {
      ok: true,
      generatedAt: new Date().toISOString(),
      dictCount: list.length,
      issues: issues,
      issuesTotal: issuesTotal,
      summary: {
        total: list.length,
        validCount: report.validCount,
        invalidCount: report.invalidCount,
        duplicateCount: report.duplicateCount,
        duplicateBatch: report.duplicateBatch,
        duplicateExisting: report.duplicateExisting,
        withPinyin: withPinyin,
        missingPinyin: byType.missing_pinyin || 0,
        warningCount: report.stats.warnings,
        issuesTotal: issuesTotal
      },
      stats: { byType: byType, warnings: report.stats.warnings },
      alphabet: alphabet
    };
  }

  /* ================================================================== */
  /* 导出                                                                */
  /* ================================================================== */
  function csvCell(v) {
    var s = v == null ? '' : String(v);
    if (/[",\r\n]/.test(s)) return '"' + s.replace(/"/g, '""') + '"';
    return s;
  }

  function canonicalForExport(e) {
    e = e || {};
    var py = trim(e.pinyin);
    return {
      word: trim(e.word),
      pinyin: py,
      initial: trim(e.initial).toUpperCase() || computeInitial(py),
      category: trim(e.category) || '其他',
      desc: trim(e.desc),
      en: trim(e.en),
      source: trim(e.source),
      license: trim(e.license),
      variants: Number(e.variants) > 0 ? Math.floor(Number(e.variants)) : 1
    };
  }

  function toCsv(entries, opts) {
    opts = opts || {};
    var cols = opts.columns || ['word', 'pinyin', 'initial', 'category', 'desc', 'en', 'source', 'license', 'variants'];
    var arr = isArr(entries) ? entries : [];
    var lines = [cols.join(',')];
    for (var i = 0; i < arr.length; i++) {
      var e = canonicalForExport(arr[i]);
      var row = [];
      for (var j = 0; j < cols.length; j++) row.push(csvCell(e[cols[j]]));
      lines.push(row.join(','));
    }
    return lines.join('\n') + '\n';
  }

  function toJson(entries, opts) {
    opts = opts || {};
    var arr = isArr(entries) ? entries : [];
    var out = { version: '1.0', kind: opts.kind || 'xz_sign_dictionary_subset' };
    if (!opts.noTimestamp) out.exportedAt = new Date().toISOString();
    out.count = arr.length;
    if (opts.filter) out.filter = opts.filter;
    out.entries = [];
    for (var i = 0; i < arr.length; i++) out.entries.push(canonicalForExport(arr[i]));
    return JSON.stringify(out, null, 2);
  }

  function buildReportJson(report) {
    report = report || {};
    return JSON.stringify({
      version: '1.0',
      kind: 'xz_sign_dictionary_validation',
      generatedAt: report.generatedAt || '',
      dictCount: report.dictCount != null ? report.dictCount : (report.summary ? report.summary.total : 0),
      summary: report.summary || {},
      stats: report.stats || { byType: {}, warnings: 0 },
      alphabet: report.alphabet || { available: false },
      issuesTotal: report.issuesTotal || 0,
      issues: isArr(report.issues) ? report.issues : []
    }, null, 2);
  }

  function buildReportMarkdown(report) {
    report = report || {};
    var lines = [];
    var s = report.summary || {};
    lines.push('# 手语词典校验报告');
    lines.push('');
    lines.push('- 生成时间：' + (report.generatedAt || ''));
    lines.push('- 校验词条数：' + (s.total != null ? s.total : 0));
    lines.push('- 有效：' + (s.validCount || 0) + '；无效：' + (s.invalidCount || 0) + '；重复：' + (s.duplicateCount || 0));
    lines.push('- 问题总数：' + (report.issuesTotal || 0) + '（警告/提示 ' + (report.stats && report.stats.warnings != null ? report.stats.warnings : (s.warningCount || 0)) + '）');
    if (report.alphabet) {
      if (report.alphabet.available) {
        lines.push('- 指语字母表覆盖：' + (report.alphabet.missingLetters.length ? ('缺少字母 ' + report.alphabet.missingLetters.join(' ')) : '全部覆盖') +
          '（来源：' + (report.alphabet.source || '') + '，字母数 ' + (report.alphabet.alphabetSize || 0) + '）');
      } else {
        lines.push('- 指语字母表覆盖：不可校验（' + (report.alphabet.reason || '无字母表数据') + '）');
      }
    }
    lines.push('');
    lines.push('## 类型统计');
    var byType = (report.stats && report.stats.byType) || {};
    var keys = Object.keys(byType);
    if (!keys.length) lines.push('- （无）');
    for (var i = 0; i < keys.length; i++) lines.push('- ' + issueLabel(keys[i]) + '（' + keys[i] + '）：' + byType[keys[i]]);
    lines.push('');
    lines.push('## 问题明细（最多 ' + MAX_ISSUES + ' 条）');
    var list = isArr(report.issues) ? report.issues : [];
    if (!list.length) lines.push('- （无）');
    for (var j = 0; j < list.length; j++) {
      var it = list[j];
      lines.push('- [' + it.severity + '] ' + it.type + ' · 第 ' + it.row + ' 行 · ' + (it.word || '—') + '：' + it.detail);
    }
    if ((report.issuesTotal || 0) > list.length) lines.push('- ……其余 ' + ((report.issuesTotal || 0) - list.length) + ' 条已省略');
    lines.push('');
    return lines.join('\n');
  }

  function fileStamp(d) {
    d = d || new Date();
    return '' + d.getFullYear() + pad2(d.getMonth() + 1) + pad2(d.getDate()) + '_' + pad2(d.getHours()) + pad2(d.getMinutes()) + pad2(d.getSeconds());
  }
  function safeFileName(s) {
    s = str(s).replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'file';
    return s.length > 60 ? s.slice(0, 60) : s;
  }

  /* ================================================================== */
  /* 本地持久化 overlay（importData 本身不落盘）                          */
  /* ================================================================== */
  function overlayEntry(e) {
    e = e || {};
    return {
      word: trim(e.word),
      pinyin: trim(e.pinyin),
      initial: trim(e.initial).toUpperCase(),
      category: trim(e.category) || '其他',
      desc: trim(e.desc),
      en: trim(e.en),
      source: trim(e.source),
      license: trim(e.license),
      variants: Number(e.variants) > 0 ? Math.floor(Number(e.variants)) : 1
    };
  }

  function parseOverlayText(txt) {
    if (!txt) return null;
    var o;
    try { o = JSON.parse(txt); } catch (e) { return null; }
    if (!o || typeof o !== 'object' || !isArr(o.entries) || !o.entries.length) return null;
    var entries = [], i, e;
    for (i = 0; i < o.entries.length; i++) {
      e = o.entries[i];
      if (e && typeof e === 'object' && trim(e.word)) entries.push(overlayEntry(e));
    }
    if (!entries.length) return null;
    return {
      version: 1,
      mode: o.mode === 'replace' ? 'replace' : 'merge',
      entries: entries,
      source: str(o.source),
      license: str(o.license),
      updatedAt: o.updatedAt || 0,
      batchCount: o.batchCount || entries.length
    };
  }

  function dedupEntries(arr) {
    var out = [], pos = {};
    for (var i = 0; i < arr.length; i++) {
      var e = overlayEntry(arr[i]);
      var k = dupKey(e.word);
      if (!k) continue;
      if (hasOwn(pos, k)) out[pos[k]] = e;
      else { pos[k] = out.length; out.push(e); }
    }
    return out;
  }

  function mergeOverlay(prev, entries, mode, meta) {
    meta = meta || {};
    var arr = isArr(entries) ? entries : [];
    var now = meta.updatedAt || Date.now();
    if (mode === 'replace') {
      return {
        version: 1,
        mode: 'replace',
        entries: dedupEntries(arr),
        source: meta.source != null ? str(meta.source) : '',
        license: meta.license != null ? str(meta.license) : '',
        updatedAt: now,
        batchCount: arr.length
      };
    }
    var base = (prev && isArr(prev.entries)) ? prev.entries.slice() : [];
    var pos = {}, i;
    for (i = 0; i < base.length; i++) pos[dupKey(base[i].word)] = i;
    for (i = 0; i < arr.length; i++) {
      var e = overlayEntry(arr[i]);
      var k = dupKey(e.word);
      if (!k) continue;
      if (hasOwn(pos, k)) base[pos[k]] = e;
      else { pos[k] = base.length; base.push(e); }
    }
    return {
      version: 1,
      mode: (prev && prev.mode === 'replace') ? 'replace' : 'merge',
      entries: base,
      source: meta.source || (prev ? prev.source : '') || '',
      license: meta.license || (prev ? prev.license : '') || '',
      updatedAt: now,
      batchCount: arr.length
    };
  }

  function readOverlay() {
    var txt = null;
    try {
      if (G.localStorage && typeof G.localStorage.getItem === 'function') txt = G.localStorage.getItem(OVERLAY_KEY);
    } catch (e) { txt = null; }
    return parseOverlayText(txt);
  }
  function writeOverlay(ov) {
    try {
      if (G.localStorage && typeof G.localStorage.setItem === 'function') {
        G.localStorage.setItem(OVERLAY_KEY, JSON.stringify(ov));
        return true;
      }
    } catch (e) {}
    return false;
  }
  function clearOverlay() {
    try { if (G.localStorage && typeof G.localStorage.removeItem === 'function') G.localStorage.removeItem(OVERLAY_KEY); return true; } catch (e) { return false; }
  }

  function replayOverlay(dict) {
    replayedFor = dict;
    var ov = readOverlay();
    if (!ov) { replayInfo = { replayed: false, count: 0, mode: 'merge', result: null }; return replayInfo; }
    var payload = [], i;
    for (i = 0; i < ov.entries.length; i++) payload.push(overlayEntry(ov.entries[i]));
    var res;
    try {
      res = dict.importData(payload, {
        format: 'json',
        mode: ov.mode === 'replace' ? 'replace' : 'merge',
        source: ov.source || '本地持久化词表回放',
        license: ov.license || '',
        sourceId: 'xz-sd-admin-overlay'
      });
    } catch (e) {
      res = { ok: false, added: 0, updated: 0, skipped: 0, errors: [{ row: 0, error: errText(e) }], errorCount: 1, total: 0 };
    }
    replayInfo = { replayed: true, count: ov.entries.length, mode: ov.mode, result: res };
    return replayInfo;
  }

  /* 示例词表：新词 / 批内重复 / 缺拼音 / 非法拼音 / 与现有词典重复 */
  function exampleText() {
    return [
      'word,pinyin,category,desc',
      '手语测试词,shou yu ce shi ci,测试,示例新增词（有效）',
      '手语测试词,shou yu ce shi ci,测试,示例批内重复（应被拒绝）',
      '无拼音示例词,,测试,示例缺拼音（可导入但需人工补拼音）',
      '非法拼音示例词,shou yu #123,测试,示例含非法拼音字符（应判无效）',
      '谢谢,xie xie,日常,示例与现有词典重复（合并时更新或跳过）'
    ].join('\n');
  }

  /* ================================================================== */
  /* 样式注入（唯一前缀 sd-）                                            */
  /* ================================================================== */
  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.sd-root{margin:6px 0 4px;border:1px solid rgba(45,110,180,.32);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(245,250,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:10px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.sd-root *{box-sizing:border-box}',
      '.sd-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.sd-title{font-size:14px;font-weight:700}',
      '.sd-sub{font-size:10.5px;color:#7a879f}',
      '.sd-head .sd-btn.clear{margin-left:auto}',
      '.sd-sec{border:1px solid rgba(23,38,74,.09);border-radius:10px;background:rgba(255,255,255,.78);padding:9px 10px;display:flex;flex-direction:column;gap:7px}',
      '.sd-sec-h{font-size:12px;font-weight:700;color:#2b3a55;display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.sd-sec-h .sd-tag{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;background:rgba(45,110,180,.1);border:1px solid rgba(45,110,180,.28);color:#22558a}',
      '.sd-statgrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(118px,1fr));gap:6px}',
      '.sd-stat{border:1px solid rgba(23,38,74,.08);border-radius:9px;background:#fff;padding:6px 8px;display:flex;flex-direction:column;gap:1px}',
      '.sd-stat.primary{border-color:rgba(45,110,180,.4);background:rgba(45,110,180,.05)}',
      '.sd-stat.warn{border-color:rgba(255,196,102,.55);background:rgba(255,196,102,.1)}',
      '.sd-stat-num{font-size:17px;font-weight:800;color:#17304f;line-height:1.2;word-break:break-all}',
      '.sd-stat-lab{font-size:10px;color:#6b7891}',
      '.sd-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.sd-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.sd-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.sd-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.sd-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.sd-badge.info{background:rgba(45,110,180,.1);border-color:rgba(45,110,180,.35);color:#22558a}',
      '.sd-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.sd-cats{display:flex;gap:4px;flex-wrap:wrap;align-items:center;font-size:10.5px;color:#4a5670}',
      '.sd-cats-h{font-weight:700;color:#44506a}',
      '.sd-cat{padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.045);border:1px solid rgba(23,38,74,.08);white-space:nowrap}',
      '.sd-sources{font-size:10.5px;color:#4a5670;word-break:break-word}',
      '.sd-note{font-size:10.5px;color:#6b7891;word-break:break-word}',
      '.sd-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.sd-textarea{width:100%;min-height:108px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:Consolas,Menlo,monospace;font-size:11px;line-height:1.5;padding:7px 9px;outline:none}',
      '.sd-textarea:focus{border-color:rgba(45,110,180,.7);box-shadow:0 0 0 2px rgba(45,110,180,.12)}',
      '.sd-input{flex:1 1 150px;min-width:120px;height:28px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#1b2436;font-family:inherit;font-size:11.5px;padding:0 8px;outline:none}',
      '.sd-input:focus{border-color:rgba(45,110,180,.7)}',
      '.sd-select{height:28px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#1b2436;font-family:inherit;font-size:11.5px;padding:0 6px;outline:none}',
      '.sd-file{font-size:10.5px;color:#4a5670;max-width:100%}',
      '.sd-btn{height:28px;font-size:11.5px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.sd-btn:hover{border-color:rgba(45,110,180,.6);color:#1d4f86;background:rgba(45,110,180,.06)}',
      '.sd-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.sd-btn.primary{background:linear-gradient(120deg,#2563a8,#3b82f6);border-color:transparent;color:#fff;font-weight:700}',
      '.sd-btn.mini{height:25px;font-size:11px;padding:0 8px}',
      '.sd-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.sd-status.ok{color:#1e7d4f}.sd-status.err{color:#a32857}.sd-status.warn{color:#8a6415}.sd-status.info{color:#22558a}',
      '.sd-empty{font-size:11px;color:#8b96ab;padding:2px}',
      '.sd-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '.sd-report{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:4px;max-height:320px;overflow-y:auto}',
      '.sd-report-sum{font-size:11px;color:#33405a;word-break:break-word;white-space:pre-wrap}',
      '.sd-issue{font-size:10.5px;color:#33405a;word-break:break-word}',
      '.sd-issue.err{color:#a32857}.sd-issue.warn{color:#8a6415}.sd-issue.info{color:#51607a}',
      '.sd-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.sd-muted{font-size:10px;color:#7a879f}',
      '@media(max-width:760px){.sd-root{padding:10px}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  /* ================================================================== */
  /* DOM 小工具                                                          */
  /* ================================================================== */
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clearNode(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function makeSelect(options) {
    var s = document.createElement('select');
    s.className = 'sd-select';
    for (var i = 0; i < options.length; i++) {
      var o = document.createElement('option');
      o.value = options[i].value;
      o.textContent = options[i].label;
      s.appendChild(o);
    }
    s.value = options[0].value;
    return s;
  }
  function fmtTime(ms) {
    if (!ms) return '';
    var d = new Date(ms);
    if (isNaN(d.getTime())) return '';
    return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' + pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }

  function downloadText(filename, text, mime) {
    try {
      var B = (typeof Blob !== 'undefined') ? Blob : G.Blob;
      if (!B) return false;
      var blob = new B([text], { type: mime || 'text/plain;charset=utf-8' });
      var U = (typeof URL !== 'undefined') ? URL : G.URL;
      if (!U || typeof U.createObjectURL !== 'function') return false;
      var url = U.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () { try { U.revokeObjectURL(url); } catch (e) {} }, 1000);
      return true;
    } catch (e2) { return false; }
  }

  /* ================================================================== */
  /* 面板渲染与交互                                                      */
  /* ================================================================== */
  function setStatus(st, kind, text) {
    var s = st.els.importStatus;
    if (!s) return;
    s.className = 'sd-status' + (kind ? ' ' + kind : '');
    s.textContent = text == null ? '' : String(text);
  }
  function setValidateStatus(st, kind, text) {
    var s = st.els.validateStatus;
    if (!s) return;
    s.className = 'sd-status' + (kind ? ' ' + kind : '');
    s.textContent = text == null ? '' : String(text);
  }
  function setExportTip(st, text) {
    if (st.els.exportTip) st.els.exportTip.textContent = text == null ? '' : String(text);
  }
  function setBusy(st, b) {
    st.busy = !!b;
    var btns = st.els.actionBtns || [];
    for (var i = 0; i < btns.length; i++) {
      try { btns[i].disabled = !!b; } catch (e) {}
    }
  }

  function renderStats(st) {
    var box = st.els.stats;
    clearNode(box);
    var dict = getDict();
    if (!dict) {
      box.appendChild(el('div', 'sd-err', '词典引擎未加载：请先加载 sign_dictionary_data.js 与 sign_dictionary.js（window.XZSignDictionary 不存在）。'));
      return;
    }
    var s;
    try { s = dict.stats(); } catch (e) {
      box.appendChild(el('div', 'sd-err', '读取词典统计失败：' + errText(e)));
      return;
    }
    var custom = 0;
    try {
      var all = dict.list({ all: true });
      for (var i = 0; i < all.length; i++) if (all[i] && all[i].origin === 'import') custom++;
    } catch (e2) {}
    var grid = el('div', 'sd-statgrid');
    function card(label, val, cls) {
      var c = el('div', 'sd-stat' + (cls ? ' ' + cls : ''));
      c.appendChild(el('div', 'sd-stat-num', String(val)));
      c.appendChild(el('div', 'sd-stat-lab', label));
      grid.appendChild(c);
    }
    var noPy = s.count - s.withPinyin;
    card('当前词条总数', s.count, 'primary');
    card('内置词条', s.builtinCount);
    card('新增/自定义词', custom);
    card('有拼音', s.withPinyin);
    card('无拼音', noPy, noPy > 0 ? 'warn' : '');
    card('导入累计（新增+更新）', s.importedCount);
    var catCount = s.categories ? Object.keys(s.categories).length : 0;
    card('分类数', catCount);
    card('官方全量词数', s.officialTotal);
    box.appendChild(grid);

    var badges = el('div', 'sd-badges');
    badges.appendChild(el('span', 'sd-badge ' + (s.isComplete ? 'ok' : 'warn'), s.isComplete ? '完整性：已覆盖官方全量（isComplete=true）' : '完整性：公开子集（isComplete=false）'));
    badges.appendChild(el('span', 'sd-badge muted', '引擎 v' + (s.version || '?')));
    if (s.updatedAt) badges.appendChild(el('span', 'sd-badge muted', '最近更新：' + fmtTime(s.updatedAt)));
    if (s.withDesc) badges.appendChild(el('span', 'sd-badge muted', '带释义/描述 ' + s.withDesc));
    box.appendChild(badges);

    if (replayInfo && replayInfo.replayed && replayInfo.result) {
      var r = replayInfo.result;
      box.appendChild(el('div', 'sd-note', '本地持久化回放：模式=' + (replayInfo.mode === 'replace' ? '覆盖' : '合并') + '，记录 ' + replayInfo.count +
        ' 条 → 新增 ' + (r.added || 0) + '，更新 ' + (r.updated || 0) + '，跳过 ' + (r.skipped || 0) + '，错误 ' + (r.errorCount != null ? r.errorCount : (r.errors ? r.errors.length : 0))));
    }

    var cats = [];
    try { cats = dict.categories ? dict.categories() : []; } catch (e3) {}
    if (cats.length) {
      var cw = el('div', 'sd-cats');
      cw.appendChild(el('span', 'sd-cats-h', '分类分布：'));
      for (var j = 0; j < cats.length; j++) cw.appendChild(el('span', 'sd-cat', cats[j].name + ' ' + cats[j].count));
      box.appendChild(cw);
    }
    if (s.sources && s.sources.length) {
      var txt = '来源：';
      for (var k = 0; k < s.sources.length; k++) {
        var src = s.sources[k];
        txt += (k ? '；' : '') + (src.name || src.id) + (src.count ? '（' + src.count + '）' : '') + (src.license ? ' · ' + src.license : '');
      }
      box.appendChild(el('div', 'sd-sources', txt));
    }
    if (s.note) box.appendChild(el('div', 'sd-note', s.note));
  }

  function refreshAll(st) {
    var dict = getDict();
    var justReplayed = null;
    if (dict && replayedFor !== dict) {
      var info = replayOverlay(dict);
      if (info && info.replayed) justReplayed = info;
    }
    renderStats(st);
    if (justReplayed) {
      var r = justReplayed.result || {};
      var applied = (r.added || 0) + (r.updated || 0) + (r.skipped || 0);
      if (r.ok || applied > 0) {
        setStatus(st, 'info', '已从本地持久化回放词表：' + justReplayed.count + ' 条（模式：' + (justReplayed.mode === 'replace' ? '覆盖' : '合并') +
          '；新增 ' + (r.added || 0) + '，更新 ' + (r.updated || 0) + '，跳过 ' + (r.skipped || 0) + '）');
      } else {
        setStatus(st, 'err', '本地持久化回放失败：' + ((r.errors && r.errors[0] && r.errors[0].error) || '未知错误'));
      }
    }
  }

  /* 解析 + 校验当前文本，并在导入区预览报告；返回 {parsed, val} 或 null */
  function previewImport(st) {
    var text = st.els.textarea.value;
    if (!trim(text)) {
      setStatus(st, 'err', '请先粘贴词表文本，或选择 JSON/CSV/TXT 文件');
      return null;
    }
    var dict = getDict();
    var mode = st.els.mode && st.els.mode.value === 'replace' ? 'replace' : 'merge';
    var parsed = parseImportText(text, 'auto');
    var existing = (dict && mode !== 'replace') ? existingKeys(dict) : [];
    var val = validateEntries(parsed.entries, existing, {
      source: st.els.source ? trim(st.els.source.value) : '',
      license: st.els.license ? trim(st.els.license.value) : ''
    });
    st.lastValidation = val;
    renderImportPreview(st, parsed, val);
    return { parsed: parsed, val: val };
  }

  function renderImportPreview(st, parsed, val) {
    var box = st.els.importReport;
    clearNode(box);
    var sum = '解析格式：' + (parsed.format || '未知') + '；共 ' + parsed.total + ' 条；有效 ' + val.validCount +
      '，无效 ' + val.invalidCount + '，重复 ' + val.duplicateCount +
      '（批内 ' + val.duplicateBatch + ' / 与现有词典 ' + val.duplicateExisting + '）；可导入 ' + val.importableCount + ' 条';
    box.appendChild(el('div', 'sd-report-sum', sum));
    var i, n = 0;
    for (i = 0; i < parsed.errors.length && n < 30; i++, n++) {
      box.appendChild(el('div', 'sd-issue err', '解析错误' + (parsed.errors[i].row ? '（第 ' + parsed.errors[i].row + ' 行）' : '') + '：' + parsed.errors[i].error));
    }
    for (i = 0; i < val.invalid.length && n < 30; i++, n++) {
      box.appendChild(el('div', 'sd-issue err', '无效 · 第 ' + val.invalid[i].row + ' 行' + (val.invalid[i].word ? '「' + val.invalid[i].word + '」' : '') + '：' + val.invalid[i].reason));
    }
    var shownDup = 0;
    for (i = 0; i < val.duplicates.length && n < 30 && shownDup < 12; i++, n++, shownDup++) {
      var d = val.duplicates[i];
      box.appendChild(el('div', 'sd-issue warn', '重复 · 第 ' + d.row + ' 行「' + d.word + '」：' + (d.where === 'batch' ? ('与本批第 ' + d.dupOfRow + ' 行重复，已忽略') : '与现有词典重复（合并时更新/跳过）')));
    }
    var warnShown = 0;
    for (i = 0; i < val.issues.length && n < 30 && warnShown < 12; i++) {
      var it = val.issues[i];
      if (it.severity === 'err') continue;
      if (it.type === 'duplicate_batch' || it.type === 'duplicate_existing') continue;
      box.appendChild(el('div', 'sd-issue ' + it.severity, '[' + issueLabel(it.type) + '] 第 ' + it.row + ' 行' + (it.word ? '「' + it.word + '」' : '') + '：' + it.detail));
      n++; warnShown++;
    }
    if (parsed.errors.length + val.invalid.length + val.duplicates.length + val.issues.length > 30) {
      box.appendChild(el('div', 'sd-muted', '（仅显示前 30 条，完整校验报告请使用「导出校验报告」或「校验输入文本」）'));
    }
  }

  function renderImportResult(st, res) {
    var box = st.els.importReport;
    clearNode(box);
    if (!res) { box.appendChild(el('div', 'sd-empty', '无导入结果')); return; }
    var errN = res.errorCount != null ? res.errorCount : (res.errors ? res.errors.length : 0);
    box.appendChild(el('div', 'sd-report-sum', '词典引擎返回：ok=' + (res.ok ? 'true' : 'false') + '；新增 ' + (res.added || 0) + '，更新 ' + (res.updated || 0) +
      '，跳过 ' + (res.skipped || 0) + '，错误 ' + errN + '；词典当前共 ' + (res.total != null ? res.total : '?') + ' 词；格式=' + (res.format || '?') + '，模式=' + (res.mode || '?')));
    var errs = res.errors || [];
    for (var i = 0; i < errs.length && i < 30; i++) {
      box.appendChild(el('div', 'sd-issue err', '引擎错误' + (errs[i].row ? '（第 ' + errs[i].row + ' 行）' : '') + '：' + errs[i].error));
    }
  }

  function renderAnalysis(st, report, title, targetBox) {
    var box = targetBox || st.els.validateReport;
    clearNode(box);
    if (!report || report.ok === false) {
      box.appendChild(el('div', 'sd-err', (report && report.error) ? report.error : '校验失败'));
      return;
    }
    var s = report.summary || {};
    var alphaTxt;
    if (report.alphabet && report.alphabet.available) {
      alphaTxt = report.alphabet.missingLetters.length
        ? ('指语字母覆盖：缺少字母 ' + report.alphabet.missingLetters.join(' ') + '（来源：' + (report.alphabet.source || '?') + '，字母数 ' + report.alphabet.alphabetSize + '）')
        : ('指语字母覆盖：全部覆盖（来源：' + (report.alphabet.source || '?') + '，字母数 ' + report.alphabet.alphabetSize + '）');
    } else {
      alphaTxt = '指语字母覆盖：不可校验（' + ((report.alphabet && report.alphabet.reason) || '无字母表数据') + '）';
    }
    box.appendChild(el('div', 'sd-report-sum',
      '校验对象：' + (title || '') + '；词条 ' + (s.total != null ? s.total : 0) + '；有效 ' + (s.validCount || 0) + '，无效 ' + (s.invalidCount || 0) +
      '，重复 ' + (s.duplicateCount || 0) + '；问题 ' + (report.issuesTotal || 0) + ' 条（警告/提示 ' + ((report.stats && report.stats.warnings) || 0) + '）'));
    box.appendChild(el('div', 'sd-report-sum', alphaTxt));
    var byType = (report.stats && report.stats.byType) || {};
    var tkeys = Object.keys(byType);
    if (tkeys.length) {
      var chips = el('div', 'sd-cats');
      chips.appendChild(el('span', 'sd-cats-h', '问题类型：'));
      for (var t = 0; t < tkeys.length; t++) chips.appendChild(el('span', 'sd-cat', issueLabel(tkeys[t]) + ' ' + byType[tkeys[t]]));
      box.appendChild(chips);
    }
    var list = isArr(report.issues) ? report.issues : [];
    if (!list.length) {
      box.appendChild(el('div', 'sd-empty', '未发现问题。'));
    } else {
      for (var i = 0; i < list.length; i++) {
        var it = list[i];
        box.appendChild(el('div', 'sd-issue ' + it.severity,
          '[' + issueLabel(it.type) + ']' + (it.row ? ' 第 ' + it.row + ' 行' : '') + (it.word ? '「' + it.word + '」' : '') + '：' + it.detail));
      }
      if ((report.issuesTotal || 0) > list.length) {
        box.appendChild(el('div', 'sd-muted', '（仅保留前 ' + list.length + ' 条，共 ' + report.issuesTotal + ' 条）'));
      }
    }
  }

  function doPreview(st) {
    if (st.busy) return;
    var r = previewImport(st);
    if (!r) return;
    var val = r.val;
    if (val.importableCount > 0) setStatus(st, 'ok', '校验预览完成：可导入 ' + val.importableCount + ' 条（无效 ' + val.invalidCount + '，重复 ' + val.duplicateCount + '）；点击「导入到词典」执行真实合并。');
    else setStatus(st, 'err', '校验预览：无可导入条目（共 ' + r.parsed.total + ' 条，无效 ' + val.invalidCount + '，重复 ' + val.duplicateCount + '）' +
      (r.parsed.errors.length ? '；' + r.parsed.errors[0].error : ''));
  }

  function doImport(st) {
    if (st.busy) return;
    var dict = getDict();
    if (!dict) { setStatus(st, 'err', '词典引擎未加载：请先加载 sign_dictionary_data.js 与 sign_dictionary.js'); return; }
    var text = st.els.textarea.value;
    if (!trim(text)) { setStatus(st, 'err', '请先粘贴词表文本，或选择 JSON/CSV/TXT 文件'); return; }
    var mode = st.els.mode && st.els.mode.value === 'replace' ? 'replace' : 'merge';
    var sourceName = trim(st.els.source && st.els.source.value) || '手语词典管理导入';
    var license = trim(st.els.license && st.els.license.value);
    setBusy(st, true);
    try {
      var parsed = parseImportText(text, 'auto');
      var existing = mode === 'replace' ? [] : existingKeys(dict);
      var val = validateEntries(parsed.entries, existing, { source: sourceName, license: license });
      st.lastValidation = val;
      renderImportPreview(st, parsed, val);
      if (val.importableCount === 0) {
        var msg = '无可导入条目：共 ' + parsed.total + ' 条，有效 0，无效 ' + val.invalidCount + '，重复 ' + val.duplicateCount;
        if (parsed.errors.length) msg += '；解析错误：' + parsed.errors[0].error;
        setStatus(st, 'err', msg);
        st.lastImport = null;
        return;
      }
      var payload = [], i;
      for (i = 0; i < val.importable.length; i++) payload.push(overlayEntry(val.importable[i]));
      var res;
      try {
        res = dict.importData(payload, {
          format: 'json',
          mode: mode === 'replace' ? 'replace' : 'merge',
          source: sourceName,
          license: license,
          sourceId: 'xz-sd-admin-import'
        });
      } catch (ex) {
        setStatus(st, 'err', '导入异常：' + errText(ex));
        st.lastImport = null;
        return;
      }
      st.lastImport = res;
      if (!res) {
        setStatus(st, 'err', '导入失败：词典引擎未返回结果');
        renderImportResult(st, null);
        return;
      }
      var applied = (res.added || 0) + (res.updated || 0) + (res.skipped || 0);
      var errN = res.errorCount != null ? res.errorCount : (res.errors ? res.errors.length : 0);
      if (res.ok || applied > 0) {
        var prev = readOverlay();
        var ov = mergeOverlay(prev, payload, mode, { source: sourceName, license: license });
        var saved = writeOverlay(ov);
        var summary = '导入完成：新增 ' + (res.added || 0) + '，更新 ' + (res.updated || 0) + '，跳过 ' + (res.skipped || 0) + '，错误 ' + errN +
          '；词典当前共 ' + res.total + ' 词（模式：' + (mode === 'replace' ? '覆盖' : '合并') + '）' +
          (saved ? '；已写入本地持久化 overlay（刷新自动回放）' : '；本地持久化不可用（刷新后不会保留）');
        if (errN && res.errors && res.errors.length) {
          summary += '；示例错误：第 ' + res.errors[0].row + ' 行 ' + res.errors[0].error;
        }
        setStatus(st, errN > 0 ? 'warn' : 'ok', summary);
      } else {
        var e0 = (res.errors && res.errors[0]) ? ('：' + res.errors[0].error + (res.errors[0].row ? '（第 ' + res.errors[0].row + ' 行）' : '')) : '';
        setStatus(st, 'err', '导入失败' + e0);
      }
      renderImportResult(st, res);
      refreshAll(st);
    } catch (ex2) {
      setStatus(st, 'err', '导入异常：' + errText(ex2));
    } finally {
      setBusy(st, false);
    }
  }

  function doValidateDict(st) {
    if (st.busy) return;
    var dict = getDict();
    if (!dict) { setValidateStatus(st, 'err', '词典引擎未加载：请先加载 sign_dictionary_data.js 与 sign_dictionary.js'); return; }
    setBusy(st, true);
    try {
      var rep = analyzeDictionary(dict);
      st.lastAnalysis = rep;
      renderAnalysis(st, rep, '当前词典', st.els.validateReport);
      if (!rep.ok) {
        setValidateStatus(st, 'err', '词典校验失败：' + (rep.error || '未知错误'));
      } else {
        var alphaTxt = rep.alphabet.available
          ? (rep.alphabet.missingLetters.length ? ('指语字母缺少：' + rep.alphabet.missingLetters.join(' ')) : '指语字母全部覆盖')
          : '指语字母覆盖不可校验（无字母表数据）';
        setValidateStatus(st, rep.issuesTotal > 0 ? 'warn' : 'ok', '词典校验完成：共 ' + rep.summary.total + ' 词，问题 ' + rep.issuesTotal + ' 条（警告/提示 ' + (rep.stats.warnings || 0) + '）；' + alphaTxt + '。');
      }
    } catch (e) {
      setValidateStatus(st, 'err', '词典校验异常：' + errText(e));
    } finally {
      setBusy(st, false);
    }
  }

  function doValidateText(st) {
    if (st.busy) return;
    var text = st.els.textarea.value;
    if (!trim(text)) { setValidateStatus(st, 'err', '请先在「导入」文本框粘贴词表文本或读取文件'); return; }
    setBusy(st, true);
    try {
      var dict = getDict();
      var parsed = parseImportText(text, 'auto');
      var val = validateEntries(parsed.entries, dict ? existingKeys(dict) : [], {});
      st.lastValidation = val;
      var cov = checkAlphabetCoverage(val.importable, dict);
      var report = {
        ok: true,
        generatedAt: new Date().toISOString(),
        summary: {
          total: val.total, validCount: val.validCount, invalidCount: val.invalidCount,
          duplicateCount: val.duplicateCount, warningCount: val.stats.warnings, issuesTotal: val.issuesTotal
        },
        stats: val.stats,
        alphabet: cov,
        issuesTotal: val.issuesTotal,
        issues: val.issues.slice()
      };
      st.lastAnalysis = report;
      renderAnalysis(st, report, '输入文本', st.els.validateReport);
      var parseErrTxt = parsed.errors.length ? ('；解析错误 ' + parsed.errors.length + ' 条') : '';
      var covTxt = cov.available
        ? (cov.missingLetters.length ? ('指语字母缺少：' + cov.missingLetters.join(' ')) : '指语字母全部覆盖')
        : '指语字母覆盖不可校验（无字母表数据）';
      setValidateStatus(st, (val.invalidCount || parsed.errors.length) ? 'warn' : 'ok',
        '文本校验完成：共 ' + parsed.total + ' 条，有效 ' + val.validCount + '，无效 ' + val.invalidCount + '，重复 ' + val.duplicateCount +
        '（批内 ' + val.duplicateBatch + ' / 现有 ' + val.duplicateExisting + '），可导入 ' + val.importableCount + parseErrTxt + '；' + covTxt + '。');
    } catch (e) {
      setValidateStatus(st, 'err', '文本校验异常：' + errText(e));
    } finally {
      setBusy(st, false);
    }
  }

  function doFillExample(st) {
    if (st.busy) return;
    st.els.textarea.value = exampleText();
    if (st.els.fileInfo) st.els.fileInfo.textContent = '已填入示例词表（含新词 / 批内重复 / 缺拼音 / 非法拼音 / 与现有词典重复）';
    setStatus(st, 'info', '已填入示例词表，可点击「校验预览」或「导入到词典」。');
    previewImport(st);
    if (st.lastValidation) {
      var v = st.lastValidation;
      setStatus(st, v.importableCount > 0 ? 'info' : 'err', '示例词表预览：共 ' + v.total + ' 条，有效 ' + v.validCount + '，无效 ' + v.invalidCount + '，重复 ' + v.duplicateCount + '（批内 ' + v.duplicateBatch + ' / 现有 ' + v.duplicateExisting + '），可导入 ' + v.importableCount + ' 条。');
    }
  }

  function doClearInput(st) {
    if (st.busy) return;
    st.els.textarea.value = '';
    if (st.els.fileInfo) st.els.fileInfo.textContent = '';
    clearNode(st.els.importReport);
    st.els.importReport.appendChild(el('div', 'sd-empty', '尚未校验或导入。粘贴词表 / 选择文件后点击「校验预览」。'));
    setStatus(st, '', '');
  }

  function ensureReport(st) {
    /* 导出校验报告始终对当前词典做一次真实校验（不混用上一次的文本校验结果） */
    var dict = getDict();
    if (!dict) return null;
    var rep = analyzeDictionary(dict);
    st.lastAnalysis = rep;
    return rep;
  }

  function exportCurrent(st, fmt) {
    var dict = getDict();
    if (!dict) { setExportTip(st, '导出失败：词典引擎未加载'); return; }
    try {
      var stamp = fileStamp();
      var text = dict.exportData(fmt === 'csv' ? 'csv' : 'json');
      var name = '手语词典_全部_' + stamp + (fmt === 'csv' ? '.csv' : '.json');
      var ok = downloadText(name, fmt === 'csv' ? '﻿' + text : text, fmt === 'csv' ? 'text/csv;charset=utf-8' : 'application/json;charset=utf-8');
      setExportTip(st, ok ? ('已导出 ' + name + '（词典共 ' + dict.count + ' 词）') : '导出失败：当前环境不支持文件下载');
    } catch (e) {
      setExportTip(st, '导出失败：' + errText(e));
    }
  }

  function exportCustom(st, fmt) {
    var dict = getDict();
    if (!dict) { setExportTip(st, '导出失败：词典引擎未加载'); return; }
    try {
      var all = dict.list({ all: true });
      var custom = [];
      for (var i = 0; i < all.length; i++) if (all[i] && all[i].origin === 'import') custom.push(all[i]);
      if (!custom.length) {
        setExportTip(st, '当前词典没有新增/自定义词（origin=import），未生成文件');
        return;
      }
      var stamp = fileStamp();
      var text = fmt === 'csv'
        ? '﻿' + toCsv(custom)
        : toJson(custom, { kind: 'xz_sign_dictionary_custom', filter: 'origin=import' });
      var name = '手语词典_新增_' + stamp + (fmt === 'csv' ? '.csv' : '.json');
      var ok = downloadText(name, text, fmt === 'csv' ? 'text/csv;charset=utf-8' : 'application/json;charset=utf-8');
      setExportTip(st, ok ? ('已导出 ' + name + '（新增/自定义 ' + custom.length + ' 词）') : '导出失败：当前环境不支持文件下载');
    } catch (e) {
      setExportTip(st, '导出失败：' + errText(e));
    }
  }

  function exportReport(st, fmt) {
    var rep = ensureReport(st);
    if (!rep || !rep.ok) { setExportTip(st, '导出失败：' + ((rep && rep.error) || '无校验报告（词典未加载）')); return; }
    var stamp = fileStamp();
    var text = fmt === 'md' ? buildReportMarkdown(rep) : buildReportJson(rep);
    var name = '手语词典_校验报告_' + stamp + (fmt === 'md' ? '.md' : '.json');
    var ok = downloadText(name, text, fmt === 'md' ? 'text/markdown;charset=utf-8' : 'application/json;charset=utf-8');
    setExportTip(st, ok ? ('已导出 ' + name + '（问题 ' + rep.issuesTotal + ' 条）') : '导出失败：当前环境不支持文件下载');
  }

  function addActionBtn(st, parent, text, cls, handler) {
    var b = el('button', 'sd-btn' + (cls ? ' ' + cls : ''), text);
    b.type = 'button';
    b.onclick = handler;
    parent.appendChild(b);
    st.els.actionBtns.push(b);
    return b;
  }

  function attachPanel(box) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.sd-root') : null;
    if (existing && existing.__sdAdmin) {
      refreshAll(existing.__sdAdmin);
      return existing;
    }

    var root = el('div', 'sd-root');
    root.setAttribute('data-panel', 'sign-dict-admin');
    var st = {
      root: root, busy: false, disposed: false,
      lastValidation: null, lastAnalysis: null, lastImport: null,
      els: { actionBtns: [] }
    };

    /* 头部 */
    var head = el('div', 'sd-head');
    head.appendChild(el('b', 'sd-title', '手语词典管理（导入 · 校验 · 导出）'));
    head.appendChild(el('span', 'sd-sub', '基于 XZSignDictionary 真实词典数据：授权/自定义词表导入合并、拼音与指语覆盖校验、JSON/CSV 导出'));
    var btnResetOverlay = el('button', 'sd-btn clear mini', '清除本地词表缓存');
    btnResetOverlay.type = 'button';
    btnResetOverlay.onclick = function () {
      if (st.busy) return;
      var ok = clearOverlay();
      replayedFor = null; replayInfo = null;
      setStatus(st, ok ? 'info' : 'err', ok ? '已清除本地持久化 overlay；刷新页面后词典将恢复为内置词表（当前内存状态不变）。' : '清除失败：本地存储不可用。');
    };
    head.appendChild(btnResetOverlay);
    root.appendChild(head);

    /* 1. 统计面板 */
    var secStats = el('div', 'sd-sec');
    var h1 = el('div', 'sd-sec-h', '词典统计');
    h1.appendChild(el('span', 'sd-tag', '实时读取 XZSignDictionary.stats()'));
    secStats.appendChild(h1);
    var statsBox = el('div', 'sd-stats');
    secStats.appendChild(statsBox);
    root.appendChild(secStats);
    st.els.stats = statsBox;

    /* 2. 导入 */
    var secImp = el('div', 'sd-sec');
    var h2 = el('div', 'sd-sec-h', '导入授权 / 自定义词表');
    h2.appendChild(el('span', 'sd-tag', 'JSON / CSV / TSV / TXT'));
    secImp.appendChild(h2);
    secImp.appendChild(el('div', 'sd-muted', 'JSON 支持 [{word,pinyin,category,...}]、{words:[...]}、{data:[...]}；CSV 首行表头兼容 word/pinyin/category 及中文别名，无表头按列推断；支持引号转义、引号内换行与 BOM。'));
    var ta = document.createElement('textarea');
    ta.className = 'sd-textarea';
    ta.placeholder = '在此粘贴词表文本（JSON 或 CSV），例如：\nword,pinyin,category,desc\n手语测试词,shou yu ce shi ci,测试,示例';
    secImp.appendChild(ta);
    st.els.textarea = ta;

    var fileRow = el('div', 'sd-row');
    var fileInput = document.createElement('input');
    fileInput.type = 'file';
    fileInput.className = 'sd-file';
    fileInput.accept = '.json,.csv,.tsv,.txt';
    fileInput.onchange = function () {
      var f = fileInput.files && fileInput.files[0];
      if (!f) return;
      var reader;
      try { reader = new FileReader(); } catch (e) {
        setStatus(st, 'err', '当前环境不支持 FileReader，请直接粘贴文本到文本框');
        return;
      }
      reader.onload = function () {
        var text = String(reader.result == null ? '' : reader.result);
        st.els.textarea.value = text;
        if (st.els.fileInfo) st.els.fileInfo.textContent = '已读取文件：' + (f.name || '未命名') + '（' + text.length + ' 字符）';
        setStatus(st, 'info', '已读取文件 ' + (f.name || '') + '，请点击「校验预览」或「导入到词典」。');
        previewImport(st);
      };
      reader.onerror = function () { setStatus(st, 'err', '读取文件失败：' + (f.name || '')); };
      try { reader.readAsText(f); } catch (e2) { setStatus(st, 'err', '读取文件异常：' + errText(e2)); }
    };
    fileRow.appendChild(fileInput);
    var fileInfo = el('span', 'sd-muted', '选择本地 .json / .csv / .tsv / .txt 文件（FileReader 读取，不上传）');
    fileRow.appendChild(fileInfo);
    secImp.appendChild(fileRow);
    st.els.fileInput = fileInput;
    st.els.fileInfo = fileInfo;

    var optRow = el('div', 'sd-row');
    var modeSel = makeSelect([
      { value: 'merge', label: '合并（推荐：保留内置词典，同名词更新/跳过）' },
      { value: 'replace', label: '覆盖（清空现有词典后仅导入本批，谨慎）' }
    ]);
    optRow.appendChild(modeSel);
    var srcInput = document.createElement('input');
    srcInput.type = 'text';
    srcInput.className = 'sd-input';
    srcInput.placeholder = '来源（可选，如：授权词表·XX）';
    optRow.appendChild(srcInput);
    var licInput = document.createElement('input');
    licInput.type = 'text';
    licInput.className = 'sd-input';
    licInput.placeholder = '授权/许可说明（可选）';
    optRow.appendChild(licInput);
    secImp.appendChild(optRow);
    st.els.mode = modeSel;
    st.els.source = srcInput;
    st.els.license = licInput;

    var btnRow = el('div', 'sd-row');
    addActionBtn(st, btnRow, '校验预览', '', function () { doPreview(st); });
    addActionBtn(st, btnRow, '导入到词典', 'primary', function () { doImport(st); });
    addActionBtn(st, btnRow, '填入示例词表', '', function () { doFillExample(st); });
    addActionBtn(st, btnRow, '清空输入', '', function () { doClearInput(st); });
    secImp.appendChild(btnRow);

    var impStatus = el('div', 'sd-status');
    secImp.appendChild(impStatus);
    st.els.importStatus = impStatus;

    var impReport = el('div', 'sd-report');
    impReport.appendChild(el('div', 'sd-empty', '尚未校验或导入。粘贴词表 / 选择文件后点击「校验预览」。'));
    secImp.appendChild(impReport);
    st.els.importReport = impReport;

    secImp.appendChild(el('div', 'sd-hint', '覆盖模式会清空内置词条与已导入词条，仅保留本批；导入结果通过本地 overlay（' + OVERLAY_KEY + '）持久化，刷新后自动回放（引擎 importData 本身不落盘）。'));
    root.appendChild(secImp);

    /* 3. 校验工具 */
    var secVal = el('div', 'sd-sec');
    var h3 = el('div', 'sd-sec-h', '校验工具');
    h3.appendChild(el('span', 'sd-tag', '重复 / 缺拼音 / 非法字符 / 指语字母覆盖 / 异常长度与空白乱码'));
    secVal.appendChild(h3);
    var valBtns = el('div', 'sd-row');
    addActionBtn(st, valBtns, '校验当前词典', 'primary', function () { doValidateDict(st); });
    addActionBtn(st, valBtns, '校验输入文本', '', function () { doValidateText(st); });
    secVal.appendChild(valBtns);
    var valStatus = el('div', 'sd-status');
    secVal.appendChild(valStatus);
    st.els.validateStatus = valStatus;
    var valReport = el('div', 'sd-report');
    valReport.appendChild(el('div', 'sd-empty', '尚未校验。点击「校验当前词典」或先粘贴文本后点击「校验输入文本」。'));
    secVal.appendChild(valReport);
    st.els.validateReport = valReport;
    secVal.appendChild(el('div', 'sd-muted', '指语字母覆盖：当前项目未提供指语字母表数据时，会如实标注「不可校验」，不会假装通过；发现 XZ_FINGERSPELL_ALPHABET / XZSignFingerspell / sign_fingerspell_data.js 时自动启用。报告最多保留前 ' + MAX_ISSUES + ' 条问题，类型统计为全量计数。'));
    root.appendChild(secVal);

    /* 4. 导出 */
    var secExp = el('div', 'sd-sec');
    var h4 = el('div', 'sd-sec-h', '导出');
    h4.appendChild(el('span', 'sd-tag', 'Blob 下载 · 文件名带时间戳'));
    secExp.appendChild(h4);
    var expRow1 = el('div', 'sd-row');
    addActionBtn(st, expRow1, '当前词典 JSON', 'mini', function () { exportCurrent(st, 'json'); });
    addActionBtn(st, expRow1, '当前词典 CSV', 'mini', function () { exportCurrent(st, 'csv'); });
    addActionBtn(st, expRow1, '仅新增/自定义词 JSON', 'mini', function () { exportCustom(st, 'json'); });
    addActionBtn(st, expRow1, '仅新增/自定义词 CSV', 'mini', function () { exportCustom(st, 'csv'); });
    secExp.appendChild(expRow1);
    var expRow2 = el('div', 'sd-row');
    addActionBtn(st, expRow2, '校验报告 JSON', 'mini', function () { exportReport(st, 'json'); });
    addActionBtn(st, expRow2, '校验报告 Markdown', 'mini', function () { exportReport(st, 'md'); });
    secExp.appendChild(expRow2);
    var expTip = el('div', 'sd-muted', '');
    secExp.appendChild(expTip);
    st.els.exportTip = expTip;
    root.appendChild(secExp);

    root.appendChild(el('div', 'sd-hint', '本地工具：仅读写本机词典与本地文件，不上传、不访问网络；新增/自定义词 = 词典中 origin=import 的词条（覆盖模式会清空内置，导出结果以当前词典实际内容为准）。'));

    root.__sdAdmin = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    refreshAll(st);
    return root;
  }

  /* 案件详情挂载：忽略 caseId（词典管理非案件专属），保持幂等 */
  function attachCaseDetail(box, caseId) {
    var root = attachPanel(box);
    if (root) {
      try { root.setAttribute('data-case', caseId == null ? '' : String(caseId)); } catch (e) {}
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    attachPanel: attachPanel,
    state: function () {
      return {
        stylesInjected: injected,
        overlayKey: OVERLAY_KEY,
        replayed: replayedFor ? true : false,
        replayInfo: replayInfo
      };
    },
    _core: {
      OVERLAY_KEY: OVERLAY_KEY,
      MAX_WORD: MAX_WORD,
      MAX_ISSUES: MAX_ISSUES,
      ISSUE_LABEL: ISSUE_LABEL,
      issueLabel: issueLabel,
      normWord: normWord,
      dupKey: dupKey,
      isGarbled: isGarbled,
      checkPinyin: checkPinyin,
      normalizePinyinPlain: normalizePinyinPlain,
      pinyinInitials: pinyinInitials,
      computeInitial: computeInitial,
      splitCsvLine: splitCsvLine,
      parseCsv: parseCsv,
      detectDelim: detectDelim,
      parseImportText: parseImportText,
      validateEntries: validateEntries,
      existingKeys: existingKeys,
      analyzeDictionary: analyzeDictionary,
      findAlphabet: findAlphabet,
      checkAlphabetCoverage: checkAlphabetCoverage,
      toCsv: toCsv,
      toJson: toJson,
      csvCell: csvCell,
      canonicalForExport: canonicalForExport,
      buildReportJson: buildReportJson,
      buildReportMarkdown: buildReportMarkdown,
      overlayEntry: overlayEntry,
      parseOverlayText: parseOverlayText,
      mergeOverlay: mergeOverlay,
      exampleText: exampleText,
      fileStamp: fileStamp,
      safeFileName: safeFileName
    }
  };
  G.XzSignDictAdmin = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
