(() => {
  const $ = (selector, root = document) => root.querySelector(selector);
  const $$ = (selector, root = document) => [...root.querySelectorAll(selector)];

  const params = new URLSearchParams(window.location.search);
  if (params.get("clean") === "1") document.documentElement.dataset.clean = "1";

  const views = new Map($$(".view").map((view) => [view.dataset.view, view]));
  const navItems = $$(".nav-item");
  const content = $("#content");
  const designSwitch = $(".design-switch");
  let toastTimer = 0;

  function setView(name, section, title) {
    const view = views.get(name);
    if (!view) return;
    $$(".view").forEach((candidate) => candidate.classList.toggle("is-active", candidate === view));
    navItems.forEach((item) => {
      const active = item.dataset.nav === name;
      item.classList.toggle("is-active", active);
      if (active) item.setAttribute("aria-current", "page");
      else item.removeAttribute("aria-current");
    });
    const activeItem = navItems.find((item) => item.dataset.nav === name);
    $("#crumb-section").textContent = section || activeItem?.dataset.section || "Home";
    $("#crumb-title").textContent = title || activeItem?.dataset.title || "Sundown";
    if (designSwitch) designSwitch.hidden = name !== "home";
    content.scrollTo({ top: 0, behavior: "instant" });
  }

  $$("[data-nav]").forEach((button) => {
    button.addEventListener("click", () => {
      setView(button.dataset.nav, button.dataset.section, button.dataset.title);
    });
  });

  const THEME_ACCENTS = { dawn: "#e58a61", horizon: "#6fc6d8" };
  const accentInput = $("#accent-color");
  const accentHex = $("#accent-hex");
  const accentReset = $("#accent-reset");
  let customAccent = null;

  function normalizeTheme(theme) {
    return ["horizon", "shallow-blue", "shallow"].includes(theme) ? "horizon" : "dawn";
  }

  function normalizeHex(value) {
    const input = (value || "").trim();
    if (/^#[0-9a-f]{6}$/i.test(input)) return input.toLowerCase();
    if (/^[0-9a-f]{6}$/i.test(input)) return `#${input.toLowerCase()}`;
    return null;
  }

  function isHex(value) {
    return Boolean(normalizeHex(value));
  }

  function hexToRgb(hex) {
    return [1, 3, 5].map((offset) => parseInt(hex.slice(offset, offset + 2), 16));
  }

  function mix(hex, target, amount) {
    const source = hexToRgb(hex);
    const to = hexToRgb(target);
    return `#${source.map((value, index) => Math.round(value + (to[index] - value) * amount).toString(16).padStart(2, "0")).join("")}`;
  }

  function luminance([r, g, b]) {
    const channel = (value) => {
      const v = value / 255;
      return v <= 0.03928 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4;
    };
    return 0.2126 * channel(r) + 0.7152 * channel(g) + 0.0722 * channel(b);
  }

  function accentInk(hex) {
    const accentL = luminance(hexToRgb(hex));
    const darkL = luminance(hexToRgb("#18100c"));
    const lightL = luminance(hexToRgb("#fff8f2"));
    const contrast = (a, b) => (Math.max(a, b) + 0.05) / (Math.min(a, b) + 0.05);
    return contrast(accentL, darkL) >= contrast(accentL, lightL) ? "#18100c" : "#fff8f2";
  }

  function syncAccentUI() {
    const themeAccent = THEME_ACCENTS[document.documentElement.dataset.theme] || THEME_ACCENTS.dawn;
    const effective = customAccent || getComputedStyle(document.documentElement).getPropertyValue("--accent").trim() || themeAccent;
    if (accentInput) accentInput.value = effective;
    if (accentHex) accentHex.value = effective.toUpperCase();
    const dots = $$(".accent-dot");
    dots.forEach((dot) => dot.classList.toggle("is-active", dot.dataset.accent.toLowerCase() === effective.toLowerCase()));
    $(".accent-custom")?.classList.toggle("is-active", Boolean(customAccent) && !dots.some((dot) => dot.classList.contains("is-active")));
    if (accentReset) accentReset.hidden = !customAccent;
  }

  function applyAccent(hex, persist) {
    const normalized = normalizeHex(hex);
    if (!normalized) return;
    customAccent = normalized;
    const [r, g, b] = hexToRgb(normalized);
    document.documentElement.style.setProperty("--accent", normalized);
    document.documentElement.style.setProperty("--accent-hi", mix(normalized, "#ffffff", 0.16));
    document.documentElement.style.setProperty("--accent-ink", accentInk(normalized));
    document.documentElement.style.setProperty("--accent-soft", `rgba(${r}, ${g}, ${b}, 0.12)`);
    syncAccentUI();
    if (persist) {
      try { localStorage.setItem("plusmc-accent", normalized); } catch { /* preview only */ }
    }
  }

  function resetAccent(persist = true) {
    customAccent = null;
    ["--accent", "--accent-hi", "--accent-ink", "--accent-soft"].forEach((property) => document.documentElement.style.removeProperty(property));
    if (persist) {
      try { localStorage.removeItem("plusmc-accent"); } catch { /* preview only */ }
    }
    syncAccentUI();
  }

  function applyTheme(theme, persist) {
    const resolved = normalizeTheme(theme);
    document.documentElement.dataset.theme = resolved;
    $$("[data-theme-choice]").forEach((button) => {
      const active = button.dataset.themeChoice === resolved;
      button.classList.toggle("is-active", active);
      button.setAttribute("aria-pressed", String(active));
    });
    syncAccentUI();
    if (persist) {
      try { localStorage.setItem("plusmc-theme", resolved); } catch { /* preview only */ }
    }
  }

  let initialTheme = params.get("theme");
  if (!["dawn", "default", "horizon", "shallow-blue", "shallow"].includes(initialTheme || "")) {
    try { initialTheme = localStorage.getItem("plusmc-theme"); } catch { initialTheme = null; }
  }
  applyTheme(initialTheme || "dawn", false);

  let initialAccent = params.get("accent");
  if (!isHex(initialAccent)) {
    try { initialAccent = localStorage.getItem("plusmc-accent"); } catch { initialAccent = null; }
  }
  if (isHex(initialAccent)) applyAccent(initialAccent, false);

  $$("[data-theme-choice]").forEach((button) => {
    button.addEventListener("click", () => applyTheme(button.dataset.themeChoice, true));
  });

  $$(".accent-dot").forEach((button) => {
    button.addEventListener("click", () => applyAccent(button.dataset.accent, true));
  });
  accentInput?.addEventListener("input", () => applyAccent(accentInput.value, true));
  accentHex?.addEventListener("change", () => {
    const value = normalizeHex(accentHex.value);
    if (value) applyAccent(value, true);
    else syncAccentUI();
  });
  accentHex?.addEventListener("keydown", (event) => {
    if (event.key === "Enter") {
      event.preventDefault();
      accentHex.blur();
    }
  });
  accentReset?.addEventListener("click", () => resetAccent(true));

  const initialView = params.get("view");
  if (initialView && views.has(initialView)) setView(initialView);

  function toast(message) {
    $("#toast-text").textContent = message;
    $("#toast").classList.add("show");
    window.clearTimeout(toastTimer);
    toastTimer = window.setTimeout(() => $("#toast").classList.remove("show"), 3400);
  }

  function openModal(id) {
    const modal = document.getElementById(id);
    if (!modal) return;
    modal.classList.add("is-open");
    modal.setAttribute("aria-hidden", "false");
    window.setTimeout(() => (modal.querySelector("input, .button.primary") || modal.querySelector("button"))?.focus(), 30);
  }

  function closeModal(modal) {
    if (!modal) return;
    modal.classList.remove("is-open");
    modal.setAttribute("aria-hidden", "true");
  }

  $$("[data-close]").forEach((button) => {
    button.addEventListener("click", () => closeModal(button.closest(".modal-layer")));
  });

  document.addEventListener("keydown", (event) => {
    if (event.key === "Escape") {
      const open = $(".modal-layer.is-open");
      if (open) closeModal(open);
    }
    if ((event.metaKey || event.ctrlKey) && event.key.toLowerCase() === "k") {
      event.preventDefault();
      toast("The command palette is not built yet.");
    }
  });

  function openUpdatePrompt() {
    openModal("prompt-modal");
  }

  if (params.get("prompt") === "1") openUpdatePrompt();

  $("#play-button").addEventListener("click", () => toast("Launching Sundown with 1.3.2."));
  $("#content-play").addEventListener("click", () => toast("Launching Sundown with 1.3.2."));
  $("#open-update").addEventListener("click", openUpdatePrompt);
  $("#content-update").addEventListener("click", openUpdatePrompt);

  $$("[data-prompt-action]").forEach((button) => {
    button.addEventListener("click", () => {
      closeModal($("#prompt-modal"));
      const action = button.dataset.promptAction;
      if (action === "install") {
        toast("1.4.0 installed. It becomes active after the client exits cleanly.");
      } else if (action === "vanilla") {
        toast("Launching Sundown without a content pack.");
      } else {
        toast("Cancelled. Nothing was installed or launched.");
      }
    });
  });

  function openAdd() {
    openModal("add-modal");
    window.setTimeout(() => $("#add-form input[name=name]")?.focus(), 60);
  }
  if (params.get("add") === "1") openAdd();
  ["#add-server-rail", "#add-server-inline", "#add-server-page", "#add-server-table"].forEach((selector) => {
    $(selector)?.addEventListener("click", openAdd);
  });

  const covers = ["icon-sundown", "icon-moss", "icon-archive"];
  let coverIndex = 0;

  $("#add-form").addEventListener("submit", (event) => {
    event.preventDefault();
    const form = event.currentTarget;
    const name = form.elements.name.value.trim() || "New server";
    const host = form.elements.host.value.trim() || "localhost";
    const port = form.elements.port.value.trim() || "25565";
    const row = document.createElement("button");
    row.type = "button";
    row.className = "server-row";
    row.dataset.serverCard = "";
    row.innerHTML = `
      <span class="server-icon ${covers[coverIndex++ % covers.length]}"></span>
      <span class="server-copy"><b></b><small></small></span>
      <span class="server-latency">—</span>`;
    row.querySelector("b").textContent = name;
    row.querySelector("small").textContent = `${host}:${port}`;
    $("#server-list").appendChild(row);
    const count = $('.nav-item[data-nav="servers"] em');
    if (count) count.textContent = String(Number(count.textContent) + 1);
    closeModal($("#add-modal"));
    form.reset();
    toast(`Added ${name}. The first play will probe it.`);
  });

  $$("[data-server-card]").forEach((card) => {
    card.addEventListener("click", () => {
      const name = card.querySelector("b")?.textContent || "Server";
      if (card.closest('[data-view="servers"]')) {
        setView("home", "Home", name);
        toast(`${name} is a placeholder profile in this design.`);
      } else {
        $$("[data-server-card]").forEach((candidate) => candidate.classList.toggle("is-selected", candidate === card));
      }
    });
  });

  $("#content-vanilla").addEventListener("click", () => {
    toast("Launching Sundown without a content pack.");
  });

  $("#check-update").addEventListener("click", () => {
    toast("1.4.0 is the newest verified revision.");
  });

  $$("[data-rollback]").forEach((button) => {
    button.addEventListener("click", () => {
      toast("Rolled back to 1.2.0. It activates on the next clean exit.");
    });
  });

  ["#browse-client", "#browse-cache"].forEach((selector) => {
    $(selector)?.addEventListener("click", () => toast("File picker is not wired in the prototype."));
  });

  $("#open-cache")?.addEventListener("click", () => toast("Opening ~/.plusmc/packs."));

  $("#clear-unused")?.addEventListener("click", (event) => {
    const button = event.currentTarget;
    button.disabled = true;
    button.textContent = "Cleared";
    $(".storage-facts b").textContent = "2.4 GB";
    $(".storage-bar i").style.width = "19%";
    toast("Cleared 1.8 GB of unused revisions.");
  });

  const offlineName = $("#offline-name");
  function syncProfileName() {
    const name = offlineName?.value.trim() || "Alex";
    const chip = $(".profile-chip");
    const label = $(".profile-chip b");
    const avatar = $(".profile-chip .avatar");
    if (label) label.textContent = name;
    if (avatar) avatar.textContent = name.charAt(0).toUpperCase();
    if (chip) chip.title = `${name} — offline profile`;
  }
  offlineName?.addEventListener("input", syncProfileName);

  $("#search-pill").addEventListener("click", () => {
    toast("The command palette is not built yet.");
  });
})();
