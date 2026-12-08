"use strict";
// First-time setup. The user picks a runtime, presses Install (which is also the acceptance of
// Apple's license, stated right above the button) and watches progress.
// Every technical step (download, disks, installer, macOS first boot) happens out of sight.
const API = location.origin;
hostText();
const pane = document.getElementById("pane");
const steps = ["welcome", "runtime", "review", "install"];
const S = { step: "welcome", runtime: "full", accepted: false, env: null, timer: null, shown: 0 };
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;

async function api(path, opts) { const r = await fetch(API + path, opts); try { return await r.json(); } catch { return {}; } }
const gb = (b) => (b / 1e9).toFixed(1).replace(/\.0$/, "") + " GB";
const CHECK = `<svg viewBox="0 0 12 12"><path d="M2.5 6.5l2.2 2.2 4.8-5"/></svg>`;

// Fills the line down the step list up to the current step.
function syncRail(step) {
  const list = document.getElementById("steps");
  const cur = steps.indexOf(step);
  list.querySelectorAll("li").forEach((li) => {
    const i = steps.indexOf(li.dataset.step);
    li.classList.toggle("done", i < cur || step === "done");
    if (i === cur) li.setAttribute("aria-current", "step"); else li.removeAttribute("aria-current");
  });
  const items = list.querySelectorAll("li");
  const target = items[Math.min(Math.max(cur, 0), items.length - 1)];
  const fill = step === "done" ? list.offsetHeight - 44 : target.offsetTop + target.offsetHeight / 2 - 22;
  list.style.setProperty("--fill", `${Math.max(0, fill)}px`);
}

// Steps slide out to the left and the next slides in from the right.
async function go(step) {
  if (pane.children.length && !reduceMotion) {
    pane.classList.remove("in"); pane.classList.add("out");
    await new Promise((r) => setTimeout(r, 200));
  }
  pane.classList.remove("out");
  S.step = step;
  syncRail(step);
  await VIEWS[step]();
  pane.classList.remove("in"); void pane.offsetWidth; pane.classList.add("in");
  const h = pane.querySelector("h2"); if (h) { h.tabIndex = -1; h.focus({ preventScroll: true }); }
}

function foot(...buttons) {
  const f = document.createElement("div"); f.className = "foot";
  for (const [label, fn, primary, disabled] of buttons) {
    const b = document.createElement("button"); b.className = "btn" + (primary ? " primary" : " quiet");
    b.textContent = label; b.onclick = fn; b.disabled = !!disabled; f.appendChild(b);
  }
  pane.appendChild(f); return f;
}

const ICON = {
  window: `<svg viewBox="0 0 20 20"><rect x="2.5" y="4" width="15" height="12" rx="2.5"/><path d="M2.5 7.5h15M5 5.8h.01M7 5.8h.01"/></svg>`,
  start: `<svg viewBox="0 0 20 20"><rect x="3" y="3" width="6" height="6" rx="1.5"/><rect x="11" y="3" width="6" height="6" rx="1.5"/><rect x="3" y="11" width="6" height="6" rx="1.5"/><rect x="11" y="11" width="6" height="6" rx="1.5"/></svg>`,
  moon: `<svg viewBox="0 0 20 20"><path d="M16 12.5A6.5 6.5 0 0 1 7.5 4a6.5 6.5 0 1 0 8.5 8.5z"/></svg>`,
};

const VIEWS = {
  welcome() {
    pane.innerHTML = `
      <div class="hero" aria-hidden="true">
        <span class="glow"></span>
        <span class="orbit"><i></i></span>
        <span class="orbit two"><i></i></span>
        <img src="/ui/wsm.png" alt="" />
      </div>
      <h2>Mac apps, at home on ${HOST.os}</h2>
      <p class="lede">${HOST.brand} quietly adds a macOS runtime to this PC. Install a Mac app once and it opens like any ${HOST.os} app.</p>
      <div class="features">
        <div class="feature"><div class="fi">${ICON.window}</div><b>Its own window</b><span>Each app on your desktop, never a Mac screen.</span></div>
        ${ON_LINUX
          ? `<div class="feature"><div class="fi">${ICON.start}</div><b>App menu</b><span>Each app in your app menu, ready to pin to your dock.</span></div>`
          : `<div class="feature"><div class="fi">${ICON.start}</div><b>Start and taskbar</b><span>Desktop icons, Start entries, pin to the taskbar.</span></div>`}
        <div class="feature"><div class="fi">${ICON.moon}</div><b>Rests when idle</b><span>Sleeps when you're done, wakes in seconds.</span></div>
      </div>`;
    foot(["Get started", () => go("runtime"), true]);
  },

  runtime() {
    pane.innerHTML = `
      <h2>Choose a runtime</h2>
      <p class="lede">You can change this later in Settings.</p>
      <div class="choices" role="radiogroup" aria-label="Runtime">
        <button class="choice" role="radio" data-v="full"><span class="dot"></span><span><b>Full compatibility <em class="tag">Recommended</em></b><span>Every macOS framework and service. Runs the widest range of apps. Uses about 5 GB of memory while Mac apps are open.</span></span></button>
        <button class="choice" role="radio" data-v="light" disabled><span class="dot"></span><span><b>Lightweight <em class="tag">Later</em></b><span>Starts faster and uses less memory, for apps that need less of macOS.</span></span></button>
      </div>`;
    const sync = () => pane.querySelectorAll(".choice").forEach((c) => c.setAttribute("aria-checked", String(c.dataset.v === S.runtime)));
    pane.querySelectorAll(".choice").forEach((c) => (c.onclick = () => { S.runtime = c.dataset.v; sync(); }));
    sync();
    foot(["Continue", () => go("review"), true], ["Back", () => go("welcome")]);
  },

  async review() {
    S.env = S.env || await api("/api/setup/plan");
    const e = S.env || {};
    const reuse = e.reuse_installer;
    const lowSpace = typeof e.free_bytes === "number" && e.free_bytes < (e.disk_needed_bytes || 40e9);
    const whpxUnavailable = e.whpx_ready === false;
    const DRIVE_KIND = { nvme: "NVMe SSD (fast)", ssd: "SSD (fast)", hdd: "Hard disk (slow)", usb: "USB drive (slow)" };
    pane.innerHTML = `
      <h2>Ready when you are</h2>
      <p class="lede">${reuse
        ? "Everything needed is already on this PC, so nothing will be downloaded."
        : "The runtime is downloaded directly from Apple."}</p>
      <dl class="facts">
        <div class="fact"><dt>Runtime</dt><dd>${e.macos_name || "macOS Tahoe"}</dd></div>
        <div class="fact"><dt>Download</dt><dd>${reuse ? "Nothing" : gb(e.download_bytes || 0)}</dd></div>
        <div class="fact"><dt>Space needed</dt><dd>About ${gb(e.disk_needed_bytes || 40e9)} on ${e.drive || (ON_LINUX ? "/" : "F:")} during setup, about 20 GB afterwards</dd></div>
        <div class="fact"><dt>Free space</dt><dd>${e.free_bytes ? gb(e.free_bytes) : "—"}</dd></div>
        ${DRIVE_KIND[e.drive_kind] ? `<div class="fact"><dt>Drive</dt><dd>${DRIVE_KIND[e.drive_kind]}</dd></div>` : ""}
      </dl>
      <div id="drive-speed"></div>
      <p class="fine" id="storage-path"></p>
      <button class="btn quiet" id="choose-storage" type="button">Choose storage location…</button>
      <p class="lede">Takes about ${e.minutes || 45} minutes. Keep using your PC meanwhile; keep it plugged in and awake.</p>
      <p class="fine">By selecting Install you agree to Apple's
        <a href="https://www.apple.com/legal/sla/" target="_blank" rel="noopener">macOS Software License Agreement</a>.
        ${HOST.brand} downloads macOS directly from Apple and never redistributes it.</p>`;
    document.getElementById("storage-path").textContent = `Runtime storage: ${e.storage_path || e.drive || "Default location"}`;
    if (e.drive_kind === "hdd" || e.drive_kind === "usb") {
      // macOS installs and runs from many small reads and writes: on a hard disk or USB drive
      // setup takes about twice as long and apps open far slower afterwards.
      const box = document.createElement("div"); box.className = "warn";
      const what = e.drive_kind === "usb" ? "a USB drive" : "a hard disk";
      box.textContent = `${e.drive || "This drive"} is ${what}. Setup takes about twice as long on it, and Mac apps open noticeably slower afterwards.` +
        (e.fast_drive ? ` ${e.fast_drive} is ${e.fast_drive_kind === "nvme" ? "an NVMe SSD" : "an SSD"} with ${gb(e.fast_drive_free)} free: choose a folder there with "Choose storage location…" for the fastest setup.`
                      : " An SSD with enough free space makes setup and macOS much faster.");
      document.getElementById("drive-speed").appendChild(box);
    }
    document.getElementById("choose-storage").onclick = async (event) => {
      event.currentTarget.disabled = true;
      const result = await api("/api/setup/storage", { method: "POST" });
      if (result.ok) { S.env = null; await go("review"); }
      else {
        event.currentTarget.disabled = false;
        if (result.error) {
          let error = document.getElementById("storage-error");
          if (!error) { error = document.createElement("p"); error.id = "storage-error"; error.className = "err"; pane.appendChild(error); }
          error.textContent = result.error;
        }
      }
    };
    if (e.emulated) {
      const note = document.createElement("div"); note.className = "warn";
      note.textContent = `This PC has an ARM processor. ${HOST.os} can't run Intel macOS directly on it, so ${HOST.brand} emulates the processor: setup takes several hours and apps run several times slower than on an Intel or AMD PC.`;
      pane.appendChild(note);
    }
    if (whpxUnavailable) {
      const warning = document.createElement("div"); warning.className = "err";
      warning.textContent = e.whpx_problem || (ON_LINUX
        ? "KVM is not available. Turn on virtualization (Intel VT-x or AMD-V) in BIOS/UEFI, and make sure /dev/kvm exists and your account can use it (the kvm group)."
        : "Windows Hypervisor Platform is not available. Turn it on in Windows Features and restart Windows. If it still does not work, check virtualization in BIOS/UEFI and ensure the Windows hypervisor can start.");
      pane.appendChild(warning);
    }
    if (lowSpace) {
      const warning = document.createElement("div"); warning.className = "err";
      warning.textContent = `There isn't enough free space on ${e.drive || "this drive"}: setup needs about ${gb(e.disk_needed_bytes || 40e9)} and ${gb(e.free_bytes || 0)} is free. Free some space or choose another storage location.`;
      pane.appendChild(warning);
    }
    foot(["Install", () => { S.accepted = true; startInstall(); }, true, lowSpace || whpxUnavailable],
         ...(whpxUnavailable ? [["Check again", async () => { S.env = null; await go("review"); }]] : []),
         ["Back", () => go("runtime")]);
  },

  install() {
    pane.innerHTML = `
      <h2>Installing the macOS runtime</h2>
      <p class="lede">You can close this window. Installation carries on in the background.</p>
      <div class="install">
        <div class="big-ring">
          <svg viewBox="0 0 184 184"><circle class="track" cx="92" cy="92" r="85"/><circle class="fill" id="ring" cx="92" cy="92" r="85"/></svg>
          <div class="num"><div><b id="pct">0%</b><small id="eta">Starting</small></div></div>
        </div>
        <ol class="phases" id="phases">
          ${PHASES.map((p) => `<li data-at="${p.at}"><span class="pi">${CHECK}</span>${p.name}</li>`).join("")}
        </ol>
      </div>
      <div class="detail" id="detail"></div>
      <div id="err"></div>`;
    S.shown = 0;
    poll();
  },

  done() {
    const colors = ["#3156ff", "#19b5f2", "#925cff", "#12a46b", "#f3b44f"];
    const bits = Array.from({ length: 14 }, (_, i) =>
      `<i style="--a:${(i * 360) / 14}deg;--c:${colors[i % colors.length]};animation-delay:${300 + (i % 3) * 40}ms"></i>`).join("");
    pane.innerHTML = `
      <div class="done-mark" aria-hidden="true">
        <span class="disc"></span>
        <svg viewBox="0 0 120 120"><path d="M36 62l16 16 34-36"/></svg>
        <span class="burst">${bits}</span>
      </div>
      <h2>You're all set</h2>
      <p class="lede">${ON_LINUX
        ? "The macOS runtime is ready. Open any .dmg, .pkg or .zip, or drop it on LSM, and it installs into your app menu."
        : "The macOS runtime is ready. Open any .dmg, .pkg or .zip, or drop it on WSM, and it installs with an icon on your Desktop."}</p>`;
    foot([`Open ${HOST.brand}`, () => (location.href = "/"), true]);
  },
};

// The checklist the ring walks through; "at" is the overall percent where each phase starts.
const PHASES = [
  { name: "Preparing this PC", at: 0 },
  { name: "Getting macOS", at: 8 },
  { name: "Installing macOS", at: 30 },
  { name: "First start", at: 75 },
  { name: "Finishing touches", at: 92 },
];

async function startInstall() {
  const r = await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: S.accepted }) });
  if (r.ok === false && r.error) {
    const box = document.createElement("div"); box.className = "err"; box.textContent = r.error;
    pane.appendChild(box);
    return;
  }
  go("install");
}

// Counts the number up smoothly instead of jumping.
function animatePercent(to) {
  const el = document.getElementById("pct"); if (!el) return;
  const from = S.shown;
  const t0 = performance.now(), dur = reduceMotion ? 0 : 900;
  const step = (t) => {
    if (document.getElementById("ring")?.classList.contains("indeterminate")) return;
    const k = dur ? Math.min(1, (t - t0) / dur) : 1;
    const v = Math.round(from + (to - from) * (1 - Math.pow(1 - k, 3)));
    el.textContent = v + "%";
    if (k < 1) requestAnimationFrame(step);
  };
  requestAnimationFrame(step);
  S.shown = to;
}

async function poll() {
  clearTimeout(S.timer);
  const s = await api("/api/setup/progress");
  const ring = document.getElementById("ring"); if (!ring) return;
  const pct = Math.max(1, Math.min(100, Math.round(s.percent || 0)));
  // Download progress belongs to individual files; copy progress is estimated from time.
  // Neither is a truthful percentage of the whole installation.
  const indeterminate = s.state === "downloading" || s.state === "copying";
  ring.classList.toggle("indeterminate", indeterminate);
  ring.style.strokeDashoffset = indeterminate ? "390" : String(534 * (1 - pct / 100));
  if (indeterminate) document.getElementById("pct").textContent = "…";
  else animatePercent(pct);
  document.getElementById("eta").textContent = s.title || "Working";
  document.getElementById("detail").textContent = s.detail || "";
  // Recovery and first-run choices are handled automatically by the runtime.
  const phasePct = s.state === "downloading" ? 8 : s.state === "installing" ? 58 : s.state === "first_boot" ? 93 : s.state === "finishing" ? 97 : pct;
  document.querySelectorAll("#phases li").forEach((li, i, all) => {
    const at = +li.dataset.at, next = i + 1 < all.length ? +all[i + 1].dataset.at : 101;
    li.classList.toggle("done", phasePct >= next || s.state === "ready");
    li.classList.toggle("now", phasePct >= at && phasePct < next && s.state !== "ready");
  });
  const err = document.getElementById("err");
  if (s.state === "failed") {
    err.innerHTML = "";
    const box = document.createElement("div"); box.className = "err"; box.textContent = s.error || "Setup stopped.";
    err.appendChild(box);
    const f = foot(["Try again", async () => { f.remove(); err.innerHTML = ""; await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: true, retry: true }) }); poll(); }, true],
                   ["Save diagnostic report", async () => { const r = await api("/api/diagnostics/export", { method: "POST" }); box.textContent = r.ok ? "Report saved to " + r.path : "Couldn't save the report."; }]);
    return;
  }
  if (s.state === "ready") { setTimeout(() => go("done"), 700); return; }
  S.timer = setTimeout(poll, 2000);
}

(async () => {
  const s = await api("/api/setup/progress");
  if (s.state && s.state !== "idle" && s.state !== "failed" && s.state !== "ready") { S.accepted = true; go("install"); }
  else go(location.hash === "#done" ? "done" : "welcome");
})();
