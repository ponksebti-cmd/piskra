(() => {
  "use strict";

  const keywords = new Set([
    "function",
    "def",
    "return",
    "if",
    "else",
    "for",
    "in",
    "while",
    "break",
    "continue",
    "true",
    "false",
    "nil",
    "and",
    "or",
    "not",
    "async",
    "thread",
    "await",
    "spawn",
    "parallel",
    "import",
    "from",
    "export",
    "as",
    "local",
    "const",
    "try",
    "catch",
    "finally",
    "throw",
  ]);
  const builtins = new Set([
    "print",
    "puts",
    "str",
    "int",
    "float",
    "range",
    "len",
    "push",
    "pop",
    "type",
    "copy",
    "sort",
    "reverse",
    "slice",
    "concat",
    "indexOf",
    "has",
    "join",
    "map",
    "filter",
    "reduce",
    "any",
    "all",
    "sum",
    "min",
    "max",
    "keys",
    "values",
    "get",
    "input",
    "wait",
    "warn",
    "error",
    "delete",
    "merge",
    "split",
    "trim",
    "replace",
    "startsWith",
    "endsWith",
    "toLower",
    "toUpper",
    "repeat",
    "substring",
    "ord",
    "chr",
    "abs",
    "floor",
    "ceil",
    "round",
    "sqrt",
    "pow",
    "globals",
    "memoryStats",
  ]);
  const escape = (value) =>
    value
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");

  function highlight(line) {
    const tokens =
      /(--[^\n]*|#[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\b\d+(?:\.\d+)?\b|\b[A-Za-z_][A-Za-z0-9_]*\b|=>|\.\.|[{}()[\],:;=+\-*/%<>!&|])/g;
    let result = "",
      cursor = 0,
      match;
    while ((match = tokens.exec(line))) {
      result += escape(line.slice(cursor, match.index));
      const text = match[0];
      let kind = "";
      if (text.startsWith("--") || text.startsWith("#")) kind = "comment";
      else if (text.startsWith('"') || text.startsWith("'")) kind = "string";
      else if (/^\d/.test(text)) kind = "number";
      else if (keywords.has(text)) kind = "keyword";
      else if (builtins.has(text)) kind = "builtin";
      else if (
        /^[A-Za-z_]/.test(text) &&
        /^\s*\(/.test(line.slice(tokens.lastIndex))
      )
        kind = "function";
      else if (
        /^[{}()[\],:;=+\-*/%<>!&|]/.test(text) ||
        text === "=>" ||
        text === ".."
      )
        kind = "operator";
      result += kind
        ? `<span class="tok-${kind}">${escape(text)}</span>`
        : escape(text);
      cursor = tokens.lastIndex;
    }
    return result + escape(line.slice(cursor));
  }

  function renderCode(code) {
    const source =
      code.dataset.source ?? code.textContent.replace(/^\n+|\n+$/g, "");
    code.dataset.source = source;
    if (code.closest('[data-language="shell"]')) {
      code.innerHTML = source
        .split("\n")
        .map(
          (line, i) =>
            `<span class="code-line" data-line="${i + 1}">${escape(line)}</span>`,
        )
        .join("");
      return;
    }
    code.innerHTML = source
      .split("\n")
      .map(
        (line, i) =>
          `<span class="code-line" data-line="${i + 1}">${highlight(line) || " "}</span>`,
      )
      .join("");
  }

  document.querySelectorAll("[data-code] code").forEach(renderCode);

  const examples = {
    hello: {
      code: `-- A simple greeting.\nfunction greet(name) {\n    return "Hello, " .. name .. "!"\n}\n\nnames = ["Ada", "Linus", "you"]\nfor name in names {\n    print(greet(name))\n}`,
      output: "Hello, Ada!  /  Hello, Linus!  /  Hello, you!",
    },
    collections: {
      code: `-- Lists, maps, and comprehensions.\nvalues = [1, "two", 3]\ndoubled = [n * 2 for n in range(1, 5)]\nuser = {name: "Ada", active: true}\n\nprint(values[2])\nprint(str(doubled[1]) .. " " .. user.name)`,
      output: "two  /  2 Ada",
    },
    tasks: {
      code: `-- Native threads with await.\nthread function double(n) {\n    return n * 2\n}\n\ntask = double(21)\nprint(await task)`,
      output: "42",
    },
    functions: {
      code: `-- Anonymous functions and cute arrows.\ndouble = n => n * 2\nprint((function(n) { return n * 2 })(21))\n\nvalues = [1, 2, 3]\nprint(join(map(values, double), ", "))\nprint(reduce(values, (acc, n) => acc + n, 0))`,
      output: "42  /  2, 4, 6  /  6",
    },
    strings: {
      code: `-- String helpers are free functions.\nname = trim("  Ada  ")\nprint("Hello, {toUpper(name)}!")\nprint(join(split("red,green", ","), " / "))\nprint(replace("a-a", "a", "b"))\nprint(substring("Piskra", 1, 3))`,
      output: "Hello, ADA!  /  red / green  /  b-b  /  Pis",
    },
  };

  const tabs = [...document.querySelectorAll("[data-example]")];
  const heroCode = document.getElementById("hero-code");
  const heroOutput = document.getElementById("hero-output");
  function selectTab(tab, focus = false) {
    const key = tab.dataset.example;
    if (!examples[key] || !heroCode) return;
    tabs.forEach((item) => {
      const selected = item === tab;
      item.setAttribute("aria-selected", String(selected));
      item.tabIndex = selected ? 0 : -1;
    });
    heroCode.dataset.source = examples[key].code;
    renderCode(heroCode);
    const panel = heroCode.closest('[role="tabpanel"]');
    if (panel) panel.setAttribute("aria-labelledby", tab.id);
    heroOutput.textContent = examples[key].output;
    if (focus) tab.focus();
  }
  tabs.forEach((tab, index) => {
    tab.addEventListener("click", () => selectTab(tab));
    tab.addEventListener("keydown", (event) => {
      if (!["ArrowLeft", "ArrowRight", "Home", "End"].includes(event.key))
        return;
      event.preventDefault();
      let next = index;
      if (event.key === "ArrowRight") next = (index + 1) % tabs.length;
      if (event.key === "ArrowLeft")
        next = (index - 1 + tabs.length) % tabs.length;
      if (event.key === "Home") next = 0;
      if (event.key === "End") next = tabs.length - 1;
      selectTab(tabs[next], true);
    });
  });

  const chartGroups = document.querySelectorAll("[data-chart-group]");
  chartGroups.forEach((group) => {
    const controls = [...group.querySelectorAll("[data-chart-target]")];
    const panels = [...group.querySelectorAll("[data-chart-panel]")];
    const status = group.querySelector('[role="status"]');
    const controlGroup = group.querySelector(".chart-controls");
    if (!controls.length || !panels.length) return;
    if (controlGroup) controlGroup.hidden = false;

    function selectChart(control, focus = false) {
      const target = document.getElementById(control.dataset.chartTarget);
      if (!target) return;
      controls.forEach((item) =>
        item.setAttribute("aria-pressed", String(item === control)),
      );
      panels.forEach((panel) => {
        panel.hidden = panel !== target;
      });
      if (status) {
        const title = target.querySelector("h4").textContent.trim();
        const values = [...target.querySelectorAll("[data-language]")]
          .map((row) => {
            const value = row
              .querySelector(".chart-value")
              .textContent.trim()
              .replace(/\s*ms$/, " milliseconds");
            return `${row.dataset.language}: ${value}`;
          })
          .join("; ");
        status.textContent = `${title}. ${values}.`;
      }
      if (focus) control.focus();
    }

    controls.forEach((control, index) => {
      control.addEventListener("click", () => selectChart(control));
      control.addEventListener("keydown", (event) => {
        if (!["ArrowLeft", "ArrowRight", "Home", "End"].includes(event.key))
          return;
        event.preventDefault();
        let next = index;
        if (event.key === "ArrowRight") next = (index + 1) % controls.length;
        if (event.key === "ArrowLeft")
          next = (index - 1 + controls.length) % controls.length;
        if (event.key === "Home") next = 0;
        if (event.key === "End") next = controls.length - 1;
        selectChart(controls[next], true);
      });
    });
  });

  async function copyText(text) {
    if (navigator.clipboard && window.isSecureContext) {
      try {
        await navigator.clipboard.writeText(text);
        return;
      } catch (_) {
        /* fall back when clipboard permission is unavailable */
      }
    }
    const active = document.activeElement;
    const area = document.createElement("textarea");
    area.value = text;
    area.style.position = "fixed";
    area.style.opacity = "0";
    document.body.appendChild(area);
    area.select();
    let copied = false;
    try {
      copied = document.execCommand("copy");
    } catch (_) {
      /* report failure below */
    }
    area.remove();
    if (active && typeof active.focus === "function") active.focus();
    if (!copied) throw new Error("copy failed");
  }

  document.querySelectorAll("[data-copy]").forEach((button) => {
    button.addEventListener("click", async () => {
      const target = document.querySelector(button.dataset.copy);
      if (!target) return;
      const text = target.dataset.source ?? target.textContent;
      const label = button.querySelector("[data-copy-label]");
      const originalLabel = button.getAttribute("aria-label") || "Copy code";
      try {
        await copyText(text);
        if (label) label.textContent = "Copied!";
        button.setAttribute("aria-label", "Copied to clipboard");
      } catch (_) {
        if (label) label.textContent = "Select to copy";
        button.setAttribute("aria-label", "Could not copy automatically");
      }
      window.setTimeout(() => {
        if (label) label.textContent = "Copy";
        button.setAttribute("aria-label", originalLabel);
      }, 1800);
    });
  });

  const menu = document.getElementById("menu-toggle");
  const nav = document.getElementById("site-nav");
  if (menu && nav) {
    function setMenu(open) {
      menu.setAttribute("aria-expanded", String(open));
      menu.setAttribute(
        "aria-label",
        open ? "Close navigation" : "Open navigation",
      );
      nav.classList.toggle("open", open);
    }
    menu.addEventListener("click", () =>
      setMenu(menu.getAttribute("aria-expanded") !== "true"),
    );
    nav
      .querySelectorAll("a")
      .forEach((link) => link.addEventListener("click", () => setMenu(false)));
    document.addEventListener("keydown", (event) => {
      if (
        event.key === "Escape" &&
        menu.getAttribute("aria-expanded") === "true"
      ) {
        setMenu(false);
        menu.focus();
      }
    });
  }

  const downloadsDialog = document.getElementById("downloads");
  if (downloadsDialog && typeof downloadsDialog.showModal === "function") {
    document.querySelectorAll("[data-open-downloads]").forEach((link) => {
      link.addEventListener("click", (event) => {
        event.preventDefault();
        if (!downloadsDialog.open) downloadsDialog.showModal();
      });
    });
    downloadsDialog.addEventListener("click", (event) => {
      if (event.target === downloadsDialog) downloadsDialog.close();
    });
  }

  // Only expose direct downloads after the release actually contains the asset.
  // If GitHub is unreachable, the release-page links remain usable.
  const downloadLinks = document.querySelectorAll("[data-asset]");
  if (downloadLinks.length) {
    fetch("https://api.github.com/repos/ponksebti-cmd/piskra/releases/tags/downloads-v0.1.0")
      .then((response) => { if (!response.ok) throw new Error("Release unavailable"); return response.json(); })
      .then((release) => {
        const available = new Set((release.assets || []).map((asset) => asset.name));
        downloadLinks.forEach((link) => {
          const name = link.dataset.asset;
          if (available.has(name)) {
            link.href = `https://github.com/ponksebti-cmd/piskra/releases/download/downloads-v0.1.0/${encodeURIComponent(name)}`;
            link.textContent = "Download .tar.gz ↓";
          } else {
            link.textContent = "Not available yet · release details ↗";
          }
        });
      })
      .catch(() => {});
  }

  if ("IntersectionObserver" in window) {
    const links = [...document.querySelectorAll("[data-scroll-link]")];
    const sections = links
      .map((link) => document.querySelector(link.getAttribute("href")))
      .filter(Boolean);
    const observer = new IntersectionObserver(
      (entries) => {
        const visible = entries
          .filter((entry) => entry.isIntersecting)
          .sort((a, b) => b.intersectionRatio - a.intersectionRatio)[0];
        if (!visible) return;
        links.forEach((link) =>
          link.classList.toggle(
            "active",
            link.getAttribute("href") === `#${visible.target.id}`,
          ),
        );
      },
      { rootMargin: "-15% 0px -55% 0px", threshold: [0, 0.2, 0.5] },
    );
    sections.forEach((section) => observer.observe(section));
  }
})();
