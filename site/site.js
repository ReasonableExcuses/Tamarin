(function () {
  var root = document.documentElement;
  var saved = null;
  try { saved = localStorage.getItem('tamarin-theme'); } catch (_) {}
  if (saved === 'light' || saved === 'dark') {
    root.setAttribute('data-theme', saved);
  }

  function effectiveTheme() {
    var attr = root.getAttribute('data-theme');
    if (attr === 'light' || attr === 'dark') return attr;
    return window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light';
  }

  function updateThemeButton(btn) {
    if (!btn) return;
    btn.textContent = effectiveTheme() === 'dark' ? 'Light' : 'Dark';
    btn.setAttribute('aria-label', 'Switch to ' + (effectiveTheme() === 'dark' ? 'light' : 'dark') + ' theme');
  }

  document.addEventListener('DOMContentLoaded', function () {
    var themeBtn = document.getElementById('theme-toggle');
    updateThemeButton(themeBtn);
    if (themeBtn) {
      themeBtn.addEventListener('click', function () {
        var next = effectiveTheme() === 'dark' ? 'light' : 'dark';
        root.setAttribute('data-theme', next);
        try { localStorage.setItem('tamarin-theme', next); } catch (_) {}
        updateThemeButton(themeBtn);
      });
    }

    var menuBtn = document.getElementById('menu-toggle');
    var nav = document.getElementById('site-nav');
    if (menuBtn && nav) {
      menuBtn.addEventListener('click', function () {
        var open = nav.classList.toggle('open');
        menuBtn.setAttribute('aria-expanded', String(open));
      });
    }

    // Syntax highlighting (zero-dependency, safe DOM construction)
    highlightAllCode();

    // Copy buttons for code blocks
    document.querySelectorAll('.copy-btn').forEach(function (btn) {
      btn.addEventListener('click', function () {
        var block = btn.closest('.code-block');
        var code = block ? block.querySelector('pre code') : null;
        if (!code || !navigator.clipboard) return;
        navigator.clipboard.writeText(code.textContent).then(function () {
          var prev = btn.textContent;
          btn.textContent = 'Copied';
          setTimeout(function () { btn.textContent = prev; }, 1400);
        });
      });
    });

    // Tab groups
    document.querySelectorAll('[data-tabs]').forEach(function (group) {
      var buttons = group.querySelectorAll('.tab-btn');
      var panels = group.querySelectorAll('.tab-panel');
      buttons.forEach(function (btn) {
        btn.addEventListener('click', function () {
          var target = btn.getAttribute('data-tab');
          buttons.forEach(function (b) { b.classList.toggle('active', b === btn); });
          panels.forEach(function (p) {
            p.classList.toggle('active', p.getAttribute('data-panel') === target);
          });
        });
      });
    });

    // Category filter buttons (benchmarks)
    document.querySelectorAll('[data-filter-group]').forEach(function (bar) {
      var targetSel = bar.getAttribute('data-filter-group');
      var buttons = bar.querySelectorAll('.filter-btn');
      var items = document.querySelectorAll(targetSel);
      buttons.forEach(function (btn) {
        btn.addEventListener('click', function () {
          var cat = btn.getAttribute('data-filter');
          buttons.forEach(function (b) { b.classList.toggle('active', b === btn); });
          items.forEach(function (el) {
            var match = cat === 'all' || (el.getAttribute('data-category') || '').split(' ').indexOf(cat) !== -1;
            el.classList.toggle('hidden', !match);
          });
        });
      });
    });

    // Live table search (docs stdlib / CLI)
    document.querySelectorAll('[data-search-target]').forEach(function (input) {
      var rows = document.querySelectorAll(input.getAttribute('data-search-target'));
      input.addEventListener('input', function () {
        var q = input.value.trim().toLowerCase();
        rows.forEach(function (row) {
          var text = row.textContent.toLowerCase();
          row.classList.toggle('hidden', q !== '' && text.indexOf(q) === -1);
        });
      });
    });

    // Sidebar TOC scroll-spy
    var tocLinks = Array.prototype.slice.call(document.querySelectorAll('.doc-sidebar a[href^="#"]'));
    if (tocLinks.length > 0 && 'IntersectionObserver' in window) {
      var targets = tocLinks.map(function (a) {
        return document.querySelector(a.getAttribute('href'));
      }).filter(Boolean);
      var observer = new IntersectionObserver(function (entries) {
        entries.forEach(function (entry) {
          if (entry.isIntersecting) {
            var id = '#' + entry.target.id;
            tocLinks.forEach(function (a) {
              a.classList.toggle('active', a.getAttribute('href') === id);
            });
          }
        });
      }, { rootMargin: '-70px 0px -70% 0px', threshold: 0 });
      targets.forEach(function (el) { observer.observe(el); });
    }
  });

  // ── Zero-dependency syntax highlighter ─────────────────────────────
  var TAM_KW = /^(?:import|public|private|struct|enum|union|typedef|const|static|extern|unsafe|if|else|for|parallel|while|do|switch|case|default|match|break|continue|return|defer|move|async|await|region|sizeof|len|fn|true|false|null)$/;
  var TAM_TYPES = /^(?:void|bool|char|int|float|double|i8|i16|i32|i64|i128|isize|u8|u16|u32|u64|u128|usize|f32|f64|string|String|Vec|Result|Option|Task|HashMap|HashSet|float4|float8|int4|int8|int16)$/;
  var LUA_KW = /^(?:local|if|then|elseif|else|end|not|and|or|function|return|true|false|nil|for|in|do|while|repeat|until)$/;
  var SH_CMD = /^(?:curl|sh|bash|irm|iex|git|cd|cmake|python|python3|tamarin|troop|export|npm|npx|code|cargo|make|ninja)$/;

  function appendTok(frag, cls, text) {
    if (!text) return;
    if (!cls) {
      frag.appendChild(document.createTextNode(text));
      return;
    }
    var span = document.createElement('span');
    span.className = 'tok-' + cls;
    span.textContent = text;
    frag.appendChild(span);
  }

  function tokenizeTamarin(src) {
    var frag = document.createDocumentFragment();
    var re = /\/\/[^\n]*|\/\*[\s\S]*?\*\/|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|@[A-Za-z_][A-Za-z0-9_]*|\b(?:0[xXbB][0-9a-fA-F_]+|\d+(?:\.\d+)?(?:[uif](?:8|16|32|64|128|size)?|f)?)\b|\b[A-Za-z_][A-Za-z0-9_]*\b|=>|->|::|\+=|-=|\*=|\/=|==|!=|<=|>=|&&|\|\|/g;
    var last = 0, m;
    while ((m = re.exec(src)) !== null) {
      if (m.index > last) appendTok(frag, null, src.slice(last, m.index));
      var t = m[0], c = t.charAt(0), cls = null;
      if (c === '/' && (t.charAt(1) === '/' || t.charAt(1) === '*')) cls = 'comment';
      else if (c === '"' || c === "'") cls = 'str';
      else if (c === '@') cls = 'attr';
      else if (c >= '0' && c <= '9') cls = 'num';
      else if (TAM_KW.test(t)) cls = 'kw';
      else if (TAM_TYPES.test(t)) cls = 'type';
      else if (/^[A-Z]/.test(t) && t.length > 1) cls = 'type';
      else if (/^[A-Za-z_]/.test(t) && src.charAt(re.lastIndex) === '(') cls = 'fn';
      else if (/^[=\-:+*\/!<>&|]/.test(c)) cls = 'op';
      appendTok(frag, cls, t);
      last = re.lastIndex;
    }
    if (last < src.length) appendTok(frag, null, src.slice(last));
    return frag;
  }

  function tokenizeShell(src) {
    var frag = document.createDocumentFragment();
    var lines = src.split('\n');
    for (var li = 0; li < lines.length; li++) {
      if (li > 0) frag.appendChild(document.createTextNode('\n'));
      var line = lines[li];
      if (/^\s*#/.test(line)) {
        appendTok(frag, 'comment', line);
        continue;
      }
      var re = /"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|https?:\/\/[^\s"'|<>]+|\$[A-Za-z_][A-Za-z0-9_]*|--?[A-Za-z][A-Za-z0-9_-]*(?:=[^\s|&<>]*)?|\||&&|\|\||<[^>]+>|[A-Za-z_][A-Za-z0-9_.-]*/g;
      var last = 0, m, expectCmd = true;
      while ((m = re.exec(line)) !== null) {
        if (m.index > last) appendTok(frag, null, line.slice(last, m.index));
        var t = m[0], c = t.charAt(0), cls = null;
        if (c === '"' || c === "'") { cls = 'str'; expectCmd = false; }
        else if (t.indexOf('http://') === 0 || t.indexOf('https://') === 0) { cls = 'str'; expectCmd = false; }
        else if (c === '$') { cls = 'var'; expectCmd = false; }
        else if (c === '|') { cls = 'op'; expectCmd = true; }
        else if (t === '&&') { cls = 'op'; expectCmd = true; }
        else if (c === '-') {
          var eq = t.indexOf('=');
          if (eq !== -1) {
            appendTok(frag, 'flag', t.slice(0, eq + 1));
            appendTok(frag, 'str', t.slice(eq + 1));
            last = re.lastIndex;
            expectCmd = false;
            continue;
          }
          cls = 'flag';
          expectCmd = false;
        } else if (c === '<') { cls = 'type'; expectCmd = false; }
        else if (expectCmd && SH_CMD.test(t)) { cls = 'kw'; expectCmd = false; }
        else { expectCmd = false; }
        appendTok(frag, cls, t);
        last = re.lastIndex;
      }
      if (last < line.length) appendTok(frag, null, line.slice(last));
    }
    return frag;
  }

  function tokenizeJson(src) {
    var frag = document.createDocumentFragment();
    var re = /"(?:\\.|[^"\\])*"(?=\s*:)|"(?:\\.|[^"\\])*"|\b(?:true|false|null)\b|-?\b\d+(?:\.\d+)?\b/g;
    var last = 0, m;
    while ((m = re.exec(src)) !== null) {
      if (m.index > last) appendTok(frag, null, src.slice(last, m.index));
      var t = m[0], cls = null;
      if (t.charAt(0) === '"') {
        cls = /^\s*:/.test(src.slice(re.lastIndex)) ? 'fn' : 'str';
      } else if (t === 'true' || t === 'false' || t === 'null') {
        cls = 'kw';
      } else {
        cls = 'num';
      }
      appendTok(frag, cls, t);
      last = re.lastIndex;
    }
    if (last < src.length) appendTok(frag, null, src.slice(last));
    return frag;
  }

  function tokenizeLua(src) {
    var frag = document.createDocumentFragment();
    var re = /--[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\b\d+(?:\.\d+)?\b|\b[A-Za-z_][A-Za-z0-9_]*\b/g;
    var last = 0, m;
    while ((m = re.exec(src)) !== null) {
      if (m.index > last) appendTok(frag, null, src.slice(last, m.index));
      var t = m[0], c = t.charAt(0), cls = null;
      if (t.indexOf('--') === 0) cls = 'comment';
      else if (c === '"' || c === "'") cls = 'str';
      else if (c >= '0' && c <= '9') cls = 'num';
      else if (LUA_KW.test(t)) cls = 'kw';
      else if (src.charAt(re.lastIndex) === '(') cls = 'fn';
      appendTok(frag, cls, t);
      last = re.lastIndex;
    }
    if (last < src.length) appendTok(frag, null, src.slice(last));
    return frag;
  }

  function tokenizeToml(src) {
    var frag = document.createDocumentFragment();
    var lines = src.split('\n');
    for (var li = 0; li < lines.length; li++) {
      if (li > 0) frag.appendChild(document.createTextNode('\n'));
      var line = lines[li];
      var sec = /^(\s*)(\[\[?[^\]]+\]?\])(\s*)$/.exec(line);
      if (sec) {
        appendTok(frag, null, sec[1]);
        appendTok(frag, 'type', sec[2]);
        appendTok(frag, null, sec[3]);
        continue;
      }
      if (/^\s*#/.test(line)) {
        appendTok(frag, 'comment', line);
        continue;
      }
      var kv = /^(\s*)([A-Za-z0-9_.-]+)(\s*=\s*)([\s\S]*)$/.exec(line);
      if (kv) {
        appendTok(frag, null, kv[1]);
        appendTok(frag, 'fn', kv[2]);
        appendTok(frag, 'op', kv[3]);
        var val = kv[4];
        var re = /#[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\b(?:true|false)\b|\b\d+(?:\.\d+)?\b/g;
        var last = 0, m;
        while ((m = re.exec(val)) !== null) {
          if (m.index > last) appendTok(frag, null, val.slice(last, m.index));
          var t = m[0], c = t.charAt(0), cls = null;
          if (c === '#') cls = 'comment';
          else if (c === '"' || c === "'") cls = 'str';
          else if (t === 'true' || t === 'false') cls = 'kw';
          else cls = 'num';
          appendTok(frag, cls, t);
          last = re.lastIndex;
        }
        if (last < val.length) appendTok(frag, null, val.slice(last));
      } else {
        appendTok(frag, null, line);
      }
    }
    return frag;
  }

  function highlightAllCode() {
    var nodes = document.querySelectorAll('pre code');
    for (var i = 0; i < nodes.length; i++) {
      var code = nodes[i];
      var m = /\blanguage-([a-z0-9-]+)\b/.exec(code.className);
      if (!m) continue;
      var lang = m[1];
      var src = code.textContent;
      var frag = null;
      if (lang === 'tamarin') frag = tokenizeTamarin(src);
      else if (lang === 'sh' || lang === 'bash' || lang === 'powershell') frag = tokenizeShell(src);
      else if (lang === 'json') frag = tokenizeJson(src);
      else if (lang === 'lua') frag = tokenizeLua(src);
      else if (lang === 'toml') frag = tokenizeToml(src);
      if (frag) {
        code.textContent = '';
        code.appendChild(frag);
      }
    }
  }
})();
