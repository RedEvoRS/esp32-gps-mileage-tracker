/* Nearby places from Overture Maps, for the end of the one trip on this page.
   The server decides what is allowed; this only asks. Names are inert text. */
(() => {
  'use strict';
  const root = document.getElementById('nearby-places');
  const outsideSwitch = document.getElementById('outside-lookup');
  const KEY = 'viewer-outside-lookup';
  let outside = false;
  let autoOn = true;
  try { autoOn = localStorage.getItem('viewer-auto-lookup') !== 'off'; } catch (_) {}
  // Off until someone turns it on in this browser.
  try { outside = localStorage.getItem(KEY) === 'on'; } catch (_) {}
  function drawSwitch() {
    outsideSwitch.textContent = outside ? 'Outside lookup: On' : 'Outside lookup: Off';
    outsideSwitch.setAttribute('aria-pressed', String(outside));
  }
  if (outsideSwitch) {
    drawSwitch();
    outsideSwitch.hidden = false;
    outsideSwitch.addEventListener('click', () => {
      outside = !outside;
      try {
        if (outside) localStorage.setItem(KEY, 'on');
        else localStorage.removeItem(KEY);
      } catch (_) {}
      drawSwitch();
      if (outside) automatic();
    });
  }
  if (!root) return;
  const status = root.querySelector('[data-nearby-status]');
  const list = root.querySelector('[data-nearby-choices]');
  const button = root.querySelector('[data-nearby-button]');
  const credit = root.querySelector('[data-nearby-credit]');
  const destination = document.getElementById('destination');
  const FAILED = 'Nearby lookup failed. Check your session and try again.';
  const POLL_MS = 1500;
  const GIVE_UP = 160;    // about four minutes; the server stops sooner
  let end = root.dataset.end;
  let busy = false;
  let shown = false;

  function feet(meters) {
    return Math.max(10, Math.round(meters * 0.328084) * 10) + ' ft';
  }
  function choice(title, detail, meters, value) {
    const row = document.createElement('button');
    const text = document.createElement('span');
    const name = document.createElement('b');
    const small = document.createElement('small');
    const away = document.createElement('i');
    row.type = 'button';
    name.textContent = title;
    small.textContent = detail;
    away.textContent = feet(meters);
    text.append(name, small);
    row.append(text, away);
    row.addEventListener('click', () => {
      destination.value = value;
      destination.dispatchEvent(new Event('input'));
      Array.from(list.children).forEach(other => other.setAttribute('aria-pressed', String(other === row)));
    });
    list.append(row);
  }
  function show(data) {
    shown = true;
    list.textContent = '';
    data.places.forEach(place => choice(place.name, place.address, place.meters,
      [place.name, place.address].filter(Boolean).join(', ')));
    if (data.address) choice('Just the nearest address', data.address.address, data.address.meters, data.address.address);
    const any = list.children.length > 0;
    status.textContent = any ? 'New place. Pick one, or type it in:' : 'Nothing mapped close by. Type the place in.';
    credit.hidden = !any;
    button.hidden = true;
  }
  function offer(message) {
    status.textContent = message;
    button.hidden = false;
  }
  async function ask(mode) {
    if (busy || shown) return;
    busy = true;
    button.hidden = true;
    let message = FAILED;
    try {
      for (let tries = 0; tries < GIVE_UP; tries++) {
        const body = new FormData();
        body.append('csrf_token', root.dataset.csrf);
        body.append('mode', mode);
        const response = await fetch(root.dataset.url, {method: 'POST', credentials: 'same-origin', body});
        const data = await response.json();
        if (data.state === 'ready') return show(data);
        if (data.state === 'missing') { message = 'New place.'; break; }
        if (data.state !== 'downloading') {
          message = data.error || "Couldn't get map data for this area. Try again in a minute.";
          break;
        }
        message = 'Still getting map data for this area. Try again in a minute.';
        status.textContent = 'Getting map data for this area. This can take a minute…';
        await new Promise(resolve => setTimeout(resolve, POLL_MS));
        // Another area may be downloading first. If a switch was turned off
        // meanwhile, this one must not start.
        if (mode === 'auto' && !(outside && autoOn)) mode = 'local';
      }
    } catch (_) {
      message = FAILED;
    } finally {
      busy = false;
    }
    offer(message);
    // The switch may have been turned on while the local check was running.
    if (mode === 'local' && outside && autoOn && message === 'New place.') automatic();
  }
  function automatic() {
    if (root.dataset.automatic !== 'true' || end !== 'empty') return;
    ask(outside && autoOn ? 'auto' : 'local');
  }
  button.addEventListener('click', () => ask('manual'));
  button.hidden = false;
  document.addEventListener('end-place', event => { end = event.detail; automatic(); });
  document.addEventListener('auto-lookup', event => { autoOn = event.detail; if (autoOn) automatic(); });
  automatic();
})();
