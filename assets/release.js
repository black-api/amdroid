// Version, download links, file names and sizes come from the newest published GitHub
// release. What is written in the page is the fallback when GitHub cannot be asked.
const API = 'https://api.github.com/repos/black-api/amdroid/releases/latest';
const OURS = 'https://github.com/black-api/amdroid/';

function apply(release) {
  const tag = String(release.tag_name || '');
  if (!/^v?\d+(\.\d+){1,3}$/.test(tag)) return;
  const version = tag.replace(/^v/, '');
  const file = (kind) => (release.assets || []).find(
    (a) => a.name.endsWith(`-${kind}.iso`) && String(a.browser_download_url).startsWith(OURS));
  const desktop = file('desktop');
  const touch = file('touch');
  if (!desktop || !touch) return;            // an unfinished release: leave the page as it is

  const all = (selector, set) => document.querySelectorAll(selector).forEach(set);
  all('[data-version]', (el) => { el.textContent = version; });
  all('[data-dl="desktop"]', (el) => { el.href = desktop.browser_download_url; });
  all('[data-dl="touch"]', (el) => { el.href = touch.browser_download_url; });
  all('[data-dl="release"]', (el) => { el.href = `${OURS}releases/tag/${encodeURIComponent(tag)}`; });
  all('[data-file="desktop"]', (el) => { el.textContent = desktop.name; });
  all('[data-file="touch"]', (el) => { el.textContent = touch.name; });
  const megabytes = Math.round(Math.max(desktop.size, touch.size) / 1e6);
  if (megabytes > 0) all('[data-size]', (el) => { el.textContent = String(megabytes); });
}

fetch(API, { headers: { Accept: 'application/vnd.github+json' } })
  .then((r) => (r.ok ? r.json() : null))
  .then((release) => { if (release) apply(release); })
  .catch(() => {});
