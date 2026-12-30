const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../mileage-viewer/static/trip-annotation.js'), 'utf8');

// Fake radios in one group: checking one unchecks the others, as in a browser.
function setup(values, checkedValue) {
  const inputs = values.map(value => {
    let on = value === checkedValue;
    const input = {value, handlers: {}, addEventListener(type, fn) { this.handlers[type] = fn; },
      uncheck() { on = false; }};
    Object.defineProperty(input, 'checked', {
      get() { return on; },
      set(next) {
        if (next) inputs.forEach(other => { if (other !== input) other.uncheck(); });
        on = Boolean(next);
      },
    });
    return input;
  });
  const next = {disabled: null};
  vm.runInNewContext(source, {document: {
    querySelector(selector) { return selector === '[data-needs-purpose]' ? next : null; },
    getElementById() { return null; },
    querySelectorAll(selector) { return selector === '.purpose-choices input' ? inputs : []; }}});
  const by = value => inputs.find(input => input.value === value);
  function checked() {
    const on = inputs.filter(input => input.checked);
    assert.equal(on.length, 1, 'exactly one purpose is checked');
    return on[0].value;
  }
  // A browser checks the clicked radio, runs its click handlers, then fires
  // change only if the radio was not already checked before the click.
  function click(value) {
    const input = by(value);
    const before = input.checked;
    input.checked = true;
    input.handlers.click();
    if (!before) input.handlers.change();
  }
  return {click, checked, next};
}

const purposes = ['', 'business', 'medical'];
let s = setup(purposes, 'business');
s.click('business');
assert.equal(s.checked(), '', 'second click on the selected purpose selects None');

s = setup(purposes, '');
assert.equal(s.next.disabled, true, 'Save & next needs a purpose');
s.click('medical');
assert.equal(s.next.disabled, false);
s.click('medical');
assert.equal(s.next.disabled, true, 'clearing the purpose disables it again');

s = setup(purposes, 'business');
s.click('medical');
assert.equal(s.checked(), 'medical', 'a different purpose is selected');
s.click('medical');
assert.equal(s.checked(), '', 'then clicking it again clears it');

s = setup(purposes, '');
s.click('');
assert.equal(s.checked(), '', 'clicking None leaves None');
s.click('business');
assert.equal(s.checked(), 'business', 'first click on an unselected purpose selects it');

// A closed year renders no purpose inputs: the script must do nothing, without throwing.
setup([], undefined);

// Places saved on earlier trips.
function knownPlaces(names) {
  const element = extra => ({handlers: {}, attributes: {}, hidden: false, addEventListener(type, fn) { this.handlers[type] = fn; },
    setAttribute(k, v) { this.attributes[k] = v; }, ...extra});
  const buttons = names.map(place => element({dataset: {place}}));
  const destination = {value: '', events: [], dispatchEvent(e) { this.events.push(e.type); this.input(); }, addEventListener(_, fn) { this.input = fn; }, focus() {}, select() { this.selected = true; }};
  const parts = {'known-place': {querySelectorAll: () => buttons}, 'other-places': element(), 'other-place': element({hidden: true}), destination};
  vm.runInNewContext(source, {Event: class { constructor(type) { this.type = type; } },
    document: {querySelector: () => null, querySelectorAll: () => [], getElementById: id => parts[id]}});
  return {buttons, destination, others: parts['other-places'], change: parts['other-place']};
}
const k = knownPlaces(['Example Hall', '<b>Example Cafe</b>']);
assert.equal(k.others.hidden, true, 'other lookups stay out of the way');
assert.equal(k.change.hidden, false);
assert.equal(k.destination.value, '');
k.buttons[1].handlers.click();
assert.equal(k.destination.value, '<b>Example Cafe</b>');
assert.deepEqual(k.destination.events, ['input']);
assert.deepEqual(k.buttons.map(b => b.attributes['aria-pressed']), ['false', 'true']);
k.destination.value = 'Somewhere new'; k.destination.input();
assert.deepEqual(k.buttons.map(b => b.attributes['aria-pressed']), ['false', 'false']);
k.change.handlers.click();
assert.equal(k.others.hidden, false);
assert.equal(k.change.hidden, true);
assert.equal(k.destination.selected, true);
console.log('trip annotation script checks passed');
