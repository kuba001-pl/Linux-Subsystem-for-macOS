// The page is shared by WSM on Windows and LSM on Linux; the host's own words live here.
// The page is only ever served by the local daemon, so the browser's platform names the host.
// Static copy: elements carry their Linux text in data-linux (text), data-linux-html (authored
// markup) or data-linux-title; data-windows-only hides what Linux doesn't have. hostText() does
// this before the page's script fills anything.
const ON_LINUX = window.lsmHost === "linux" ||
  (/Linux|X11/.test(navigator.userAgent) && !/Windows|Android/.test(navigator.userAgent));

const HOST = ON_LINUX
  ? { brand: "LSM", os: "Linux", files: "your file manager", manager: "LSM Manager" }
  : { brand: "WSM", os: "Windows", files: "File Explorer", manager: "WSM Manager" };

document.documentElement.classList.toggle("host-linux", ON_LINUX);

function hostText() {
  if (!ON_LINUX) return;
  document.title = document.title.replace(/\bWSM\b/g, "LSM");
  for (const el of document.querySelectorAll("[data-linux]")) el.textContent = el.dataset.linux;
  for (const el of document.querySelectorAll("[data-linux-html]")) el.innerHTML = el.dataset.linuxHtml;
  for (const el of document.querySelectorAll("[data-linux-title]")) el.title = el.dataset.linuxTitle;
  for (const el of document.querySelectorAll("[data-windows-only]")) el.hidden = true;
}
