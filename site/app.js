const INSTALL_CMDS = {
  ps: "irm https://raw.githubusercontent.com/ReasonableExcuses/Tamarin/main/scripts/install.ps1 | iex",
  sh: "curl -fsSL https://raw.githubusercontent.com/ReasonableExcuses/Tamarin/main/scripts/install.sh | sh",
  troop: "troop new my_app --bin && cd my_app && troop run --release"
};

const CODE_SAMPLES = {
  simd: `// Safe first-class float8 SIMD + race-free parallel for (0 unsafe)
@layout(scan)
struct Body {
    float x; float y; float vx; float vy;
};

void step_physics(float8 xs[4096], float8 ys[4096],
                  float8 vxs[4096], float8 vys[4096], float dt) {
    float8 vdt = float8(dt);
    parallel for (int g = 0; g < 4096; g++) {
        float8 px = xs[g];
        float8 py = ys[g];
        xs[g] = px + vxs[g] * vdt;
        ys[g] = py + vys[g] * vdt;
    }
}`,
  ergonomics: `// C ergonomics: sizeof, typedef, defer (LIFO), safe switch, do-while
typedef u32 Magic;

@c_layout
struct PacketHeader {
    Magic magic;
    u16 version;
    u16 flags;
    u64 length;
};

int handle_packet(int kind) {
    u8 scratch[sizeof(PacketHeader)]; // compile-time 16 bytes
    defer cleanup_scratch(scratch);   // runs on exit, return, break, continue

    int code = 0;
    switch (kind) {                   // never implicitly falls through
        case 1: code = 100;
        case 2: code = 200;
        default: code = -1;
    }
    return code;
}`,
  cabi: `// Zero-glue C99 ABI export + automated header (--emit-header)
@c_layout
public struct Vec2 {
    float x;
    float y;
};

@export
public float vec2_dot(Vec2 a, Vec2 b) {
    return a.x * b.x + a.y * b.y;
}

// Build shared library & matching C99 header:
//   tamarin build -O3 --shared --emit-header=vec.h vec.tmn -o libvec.dll`
};

function escapeHtml(s) {
  return s.replaceAll("&", "&amp;").replaceAll("<", "&lt;").replaceAll(">", "&gt;");
}

function highlight(src) {
  const tokenRe = /(\/\/[^\n]*|"(?:\\.|[^"\\])*"|@[a-zA-Z_][a-zA-Z0-9_]*|\b(?:struct|typedef|public|static|const|void|int|float|float8|float4|u8|u16|u32|u64|return|switch|case|default|defer|parallel|for|if|else|match|enum|async|await|move|do|while|break|continue)\b|\b\d+(?:\.\d+)?f?\b)/g;
  let out = "";
  let last = 0;
  for (const m of src.matchAll(tokenRe)) {
    out += escapeHtml(src.slice(last, m.index));
    const tok = m[0];
    let cls = "tok-kw";
    if (tok.startsWith("//")) cls = "tok-cmt";
    else if (tok.startsWith("\"")) cls = "tok-str";
    else if (tok.startsWith("@")) cls = "tok-attr";
    else if (/^\d/.test(tok)) cls = "tok-num";
    out += `<span class="${cls}">${escapeHtml(tok)}</span>`;
    last = m.index + tok.length;
  }
  out += escapeHtml(src.slice(last));
  return out;
}

// Install tabs
const installCmd = document.getElementById("installCmd");
document.querySelectorAll("[data-install]").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll("[data-install]").forEach((b) => b.classList.remove("active"));
    btn.classList.add("active");
    installCmd.textContent = INSTALL_CMDS[btn.dataset.install];
  });
});

// Copy button
const copyBtn = document.getElementById("copyBtn");
copyBtn.addEventListener("click", async () => {
  try {
    await navigator.clipboard.writeText(installCmd.textContent);
    copyBtn.textContent = "Copied!";
    setTimeout(() => { copyBtn.textContent = "Copy"; }, 1400);
  } catch {
    copyBtn.textContent = "Select text";
    setTimeout(() => { copyBtn.textContent = "Copy"; }, 1400);
  }
});

// Code showcase tabs
const codeDisplay = document.getElementById("codeDisplay");
codeDisplay.innerHTML = highlight(CODE_SAMPLES.simd);
document.querySelectorAll("[data-code]").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll("[data-code]").forEach((b) => b.classList.remove("active"));
    btn.classList.add("active");
    codeDisplay.innerHTML = highlight(CODE_SAMPLES[btn.dataset.code]);
  });
});

// Theme toggle
const html = document.documentElement;
const saved = localStorage.getItem("tamarin-theme");
if (saved === "light" || saved === "dark") html.dataset.theme = saved;
document.getElementById("themeToggle").addEventListener("click", () => {
  const next = html.dataset.theme === "dark" ? "light" : "dark";
  html.dataset.theme = next;
  localStorage.setItem("tamarin-theme", next);
});
