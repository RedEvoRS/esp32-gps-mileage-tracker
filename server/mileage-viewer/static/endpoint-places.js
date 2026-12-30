/* Endpoint requests share one queue. Provider text is always inert text. */
(() => {
  'use strict';
  const useEnd = document.getElementById('use-end-place');
  const endLabel = document.querySelector('[data-endpoint="end"] [data-place-label]');
  const suggestionLabel = document.getElementById('end-suggestion');
  let endSuggestion = useEnd && !useEnd.disabled ? endLabel.textContent : '';
  const destination = document.getElementById('destination');
  const autofillNote = document.getElementById('destination-autofill');
  // Auto lookup may fill an empty Destination with the end suggestion. It never
  // replaces a saved or typed destination, and nothing is saved until Save.
  let autofilled = null;
  let destinationTouched = false;
  if (destination) destination.addEventListener('input', () => {
    destinationTouched = true;
    if (autofillNote) autofillNote.hidden = true;
  });
  function autofill() {
    if (!destination || destination.dataset.autofill !== 'true') return;
    if (!(autoAllowed && autoLookup) || !destination || !endSuggestion || destinationTouched) return;
    const untouchedFill = autofilled !== null && destination.value === autofilled;
    if (destination.value.trim() !== '' && !untouchedFill) return;
    destination.value = endSuggestion;
    autofilled = endSuggestion;
    if (autofillNote) autofillNote.hidden = false;
  }
  const forms = Array.from(document.querySelectorAll('form[data-place-lookup]'));
  const completed = new Set(forms.filter(form => form.dataset.placeCached === 'true'));
  const failed = new Set();
  const queued = new Set();
  const queue = [];
  const automatic = new Set();
  let busy = false;
  forms.forEach(form => { form.querySelector('button').disabled = false; });
  function syncSuggestion(form, text) {
    if (form.closest('[data-endpoint]').dataset.endpoint !== 'end') return;
    if (suggestionLabel) suggestionLabel.textContent = 'End: ' +
      (text === 'No mapped address found.' ? 'no mapped address found' : text);
    if (useEnd) useEnd.disabled = true;
  }
  // Nearby places runs only once this end lookup has come up empty.
  function announceEnd(state) {
    document.dispatchEvent(new CustomEvent('end-place', {detail: state}));
  }
  async function drain() {
    if (busy) return;
    busy = true;
    while (queue.length) {
      const form = queue.shift();
      const container = form.closest('[data-endpoint]');
      const label = container.querySelector('[data-place-label]');
      label.textContent = 'Looking up place…';
      try {
        const lookup = () => {
          const body = new FormData(form);
          // The server refuses automatic lookups of saved trips to an outside provider.
          if (automatic.has(form)) body.append('auto', '1');
          return fetch(form.action, {method: 'POST', credentials: 'same-origin', body});
        };
        let response = await lookup();
        let data = await response.json();
        if (response.status === 429 && typeof data.retry_after === 'number' &&
            data.retry_after >= 0 && data.retry_after <= 60) {
          label.textContent = 'Waiting for the lookup provider\u2026';
          await new Promise(resolve => setTimeout(resolve, data.retry_after * 1000));
          response = await lookup();
          data = await response.json();
        }
        if (!response.ok || typeof data.label !== 'string') {
          failed.add(form);
          label.textContent = data.error || 'Address lookup failed. Try again later.';
        } else {
          failed.delete(form);
          completed.add(form);
          label.textContent = data.label || 'No mapped address found.';
          if (container.dataset.endpoint === 'end' && useEnd) {
            endSuggestion = data.label;
            useEnd.disabled = !endSuggestion;
            autofill();
          }
          if (container.dataset.endpoint === 'end') announceEnd(data.label ? 'found' : 'empty');
        }
      } catch (_) {
        failed.add(form);
        label.textContent = 'Address lookup failed. Check your session and try again.';
      } finally {
        if (container.dataset.endpoint === 'end') {
          syncSuggestion(form, label.textContent);
          if (useEnd) useEnd.disabled = failed.has(form) || !endSuggestion;
        }
        queued.delete(form);
        automatic.delete(form);
        updateAutoLookup();
        form.querySelector('button').removeAttribute('aria-disabled');
      }
    }
    busy = false;
  }
  function enqueue(form, auto = false) {
    if (queued.has(form)) return;
    if (auto) automatic.add(form);
    failed.delete(form);
    queued.add(form);
    updateAutoLookup();
    queue.push(form);
    syncSuggestion(form, 'looking up\u2026');
    form.querySelector('button').setAttribute('aria-disabled', 'true');
    form.closest('[data-endpoint]').querySelector('[data-place-label]').textContent =
      'Waiting for the other lookup…';
    return drain();
  }
  forms.forEach(form => form.addEventListener('submit', event => {
    event.preventDefault();
    return enqueue(form);
  }));
  function lookupMissing(auto) {
    forms.forEach(form => { if (!completed.has(form)) enqueue(form, auto); });
  }
  const both = document.getElementById('lookup-both-places');
  if (both) {
    both.disabled = false;
    both.addEventListener('click', () => lookupMissing(false));
  }
  if (useEnd) useEnd.addEventListener('click', () => {
    if (useEnd.disabled || !endSuggestion || !destination) return;
    destination.value = endSuggestion;
    // Use is an explicit choice: later lookups must not replace it.
    destinationTouched = true;
    if (autofillNote) autofillNote.hidden = true;
    destination.focus();
  });
  const autoAllowed = document.currentScript && document.currentScript.dataset.autoLookup === 'true';
  // Nearby places obeys the same switch, also without automatic address lookup.
  const switchAllowed = autoAllowed ||
    (document.currentScript && document.currentScript.dataset.autoSwitch === 'true');
  const autoSwitch = document.getElementById('auto-lookup');
  const autoStatus = document.querySelector('[data-auto-lookup-status]');
  let autoLookup = true;
  try { autoLookup = localStorage.getItem('viewer-auto-lookup') !== 'off'; } catch (_) {}
  function updateAutoLookup() {
    const active = autoAllowed && autoLookup;
    if (both) both.hidden = active;
    forms.forEach(form => {
      const button = form.querySelector('button');
      button.hidden = active && !failed.has(form);
      button.textContent = active && failed.has(form) ? 'Try again' :
        'Look up ' + form.closest('[data-endpoint]').dataset.endpoint + ' place';
    });
    if (autoSwitch) {
      autoSwitch.textContent = autoLookup ? 'Auto lookup: On' : 'Auto lookup: Off';
      autoSwitch.setAttribute('aria-pressed', String(autoLookup));
    }
    if (autoStatus && autoAllowed) autoStatus.textContent = autoLookup
      ? 'Uncached endpoints are looked up when a trip opens.'
      : 'Automatic lookup is off in this browser. Nothing is sent until you click.';
  }
  if (document.documentElement) document.documentElement.classList.remove('auto-places');
  if (switchAllowed) {
    updateAutoLookup();
    if (autoSwitch) {
      autoSwitch.addEventListener('click', () => {
        autoLookup = !autoLookup;
        try {
          if (autoLookup) localStorage.removeItem('viewer-auto-lookup');
          else localStorage.setItem('viewer-auto-lookup', 'off');
        } catch (_) {}
        updateAutoLookup();
        document.dispatchEvent(new CustomEvent('auto-lookup', {detail: autoLookup}));
        if (autoAllowed && autoLookup) {
          autofill();
          lookupMissing(true);
        }
      });
      autoSwitch.hidden = false;
    }
    if (autoAllowed && autoLookup) {
      autofill();
      lookupMissing(true);
    }
  }
})();
