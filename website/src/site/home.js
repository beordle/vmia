// The wisp.me homepage's only script (website/README.md): the Copy buttons, the terminal card's
// counter, which stands still for those who ask for less motion, and the migration table's notes,
// opened when a cell's note is followed. The page reads the same without it.
'use strict';

// A link to a note in a closed <details> opens it first, so that the browser can scroll to it.
function openNote() {
  const note = location.hash.startsWith('#mig-') && document.getElementById(location.hash.slice(1));
  const details = note && note.closest('details');
  if (details && !details.open) {
    details.open = true;
    note.scrollIntoView();
  }
}
window.addEventListener('hashchange', openNote);
openNote();

document.addEventListener('click', async (event) => {
  const button = event.target.closest('button[data-copy]');
  if (!button) return;
  const text = button.getAttribute('data-copy');
  const label = button.textContent;
  try {
    await navigator.clipboard.writeText(text);
    button.setAttribute('data-done', '');
    button.textContent = button.getAttribute('data-copied') || 'Copied';
  } catch {
    // No clipboard (an insecure context, a refusal): select the command for a manual copy.
    const code = button.closest('.cmd')?.querySelector('pre code');
    if (code) window.getSelection()?.selectAllChildren(code);
    return;
  }
  setTimeout(() => {
    button.removeAttribute('data-done');
    button.textContent = label;
  }, 1600);
});

const tick = document.querySelector('[data-tick]');
const still = window.matchMedia('(prefers-reduced-motion: reduce)');
if (tick) {
  let count = Number(tick.textContent) || 0;
  setInterval(() => {
    if (still.matches || document.hidden) return;
    count += 1;
    tick.textContent = String(count);
  }, 1000);
}
