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
})();
