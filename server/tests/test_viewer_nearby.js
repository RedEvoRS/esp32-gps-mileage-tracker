const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../mileage-viewer/static/nearby-places.js'), 'utf8');
const tick = async () => { for (let i = 0; i < 5; i++) await new Promise(resolve => setImmediate(resolve)); };

class Element {
  constructor() { this.children = []; this.attributes = {}; this.handlers = {}; this.dataset = {}; this.hidden = true; this.text = ''; }
  set textContent(value) { this.text = value; if (value === '') this.children = []; }
  get textContent() { return this.text; }
  setAttribute(k, v) { this.attributes[k] = v; }
  addEventListener(type, fn) { this.handlers[type] = fn; }
  append(...items) { this.children.push(...items); }
  click() { return this.handlers.click(); }
  focus() { Element.focused = this; }
}

function setup({end = 'empty', automatic = 'true', storage = {}, blocked = false, closed = false} = {}) {
  const parts = {status: new Element(), choices: new Element(), button: new Element(), credit: new Element(), more: new Element()};
  const root = {dataset: {url: '/nearby', csrf: 'token', end, automatic},
    querySelector(s) { return parts[s.match(/data-nearby-(\w+)/)[1]]; }};
  const outside = new Element();
  const destination = {value: '', events: [], inputs: [], addEventListener(_, fn) { this.inputs.push(fn); },
    dispatchEvent(e) { this.events.push(e.type); this.inputs.forEach(fn => fn()); },
    type(text) { this.value = text; this.inputs.forEach(fn => fn()); }};
  const listeners = {};
  const calls = [];
  const timers = [];
  const store = new Map(Object.entries(storage));
  const guard = fn => (...args) => { if (blocked) throw Error('blocked'); return fn(...args); };
  vm.runInNewContext(source, {
    localStorage: {getItem: guard(k => store.has(k) ? store.get(k) : null), setItem: guard((k, v) => store.set(k, v)),
      removeItem: guard(k => store.delete(k))},
    setTimeout(fn) { timers.push(fn); },
    Event: class { constructor(type) { this.type = type; } },
    FormData: class { append(k, v) { this[k] = v; } },
    fetch(url, options) { return new Promise((resolve, reject) => calls.push({url, mode: options.body.mode, csrf: options.body.csrf_token, resolve, reject})); },
    document: {getElementById: id => ({'nearby-places': closed ? null : root, 'outside-lookup': outside, destination})[id],
      createElement: () => new Element(), addEventListener(type, fn) { listeners[type] = fn; }},
  });
  return {...parts, outside, destination, calls, timers, store,
    emit(type, detail) { listeners[type]({detail}); },
    async reply(data) { calls.at(-1).resolve({json: async () => data}); await tick(); }};
}
const ON = {'viewer-outside-lookup': 'on'};
const READY = {state: 'ready', places: [{name: '<b>Placeholder Diner</b>', address: '100 Example St', meters: 29}, {name: 'Sample Shop', address: '', meters: 1}],
  address: {address: '102 Example St', meters: 18}};

async function run() {
  // Off until turned on in this browser: only this server is asked.
  const off = setup();
  assert.equal(off.outside.textContent, 'Outside lookup: Off');
  assert.equal(off.outside.hidden, false);
  assert.deepEqual(off.calls.map(c => [c.url, c.mode, c.csrf]), [['/nearby', 'local', 'token']]);
  await off.reply({state: 'missing'});
  assert.equal(off.button.hidden, false);
  assert.equal(off.calls.length, 1);
  off.outside.click();
  assert.equal(off.store.get('viewer-outside-lookup'), 'on');
  assert.equal(off.outside.attributes['aria-pressed'], 'true');
  assert.equal(off.calls.at(-1).mode, 'auto', 'switching on looks up this trip');
  await off.reply({state: 'downloading'});
  assert.match(off.status.textContent, /can take a minute/);
  assert.equal(off.button.hidden, true);
  off.timers.pop()(); await tick();
  assert.equal(off.calls.at(-1).mode, 'auto', 'it asks again until the download ends');
  await off.reply(READY);
  assert.equal(off.choices.children.length, 3);
  assert.equal(off.credit.hidden, false);
  assert.equal(off.destination.value, '', 'nothing is filled until someone picks');
  const [first, second, nearest] = off.choices.children;
  assert.equal(first.children[0].children[0].textContent, '<b>Placeholder Diner</b>', 'names are text');
  assert.equal(first.children[1].textContent, '100 ft');
  assert.equal(second.children[1].textContent, '10 ft');
  first.click();
  assert.equal(off.destination.value, '<b>Placeholder Diner</b>, 100 Example St');
  assert.deepEqual(off.destination.events, ['input'], 'counts as an edit, so autofill leaves it alone');
  second.click(); assert.equal(off.destination.value, 'Sample Shop');
  nearest.click(); assert.equal(off.destination.value, '102 Example St');
  assert.deepEqual(off.choices.children.map(c => c.attributes['aria-pressed']), ['false', 'false', 'true']);

  // Turned off while another area's download is still running: this area's must not start.
  for (const turnOff of [p => p.outside.click(), p => p.emit('auto-lookup', false)]) {
    const stop = setup({storage: ON});
    await stop.reply({state: 'downloading'});
    turnOff(stop);
    stop.timers.pop()(); await tick();
    assert.equal(stop.calls.at(-1).mode, 'local');
    await stop.reply({state: 'missing'});
    assert.equal(stop.button.hidden, false);
    assert.equal(stop.calls.length, 2);
  }
  const clicked = setup();
  await clicked.reply({state: 'missing'});
  clicked.button.click();
  await clicked.reply({state: 'downloading'});
  clicked.timers.pop()(); await tick();
  assert.equal(clicked.calls.at(-1).mode, 'manual', 'a click needs no switch');

  assert.equal(setup({storage: ON}).calls[0].mode, 'auto');
  // A long list starts short, opens on request and folds to the choice.
  const many = count => ({state: 'ready', address: READY.address,
    places: Array.from({length: count}, (_, i) => ({name: 'Shop ' + (i + 1), address: '', meters: 10 * (i + 1)}))});
  const list = setup({storage: ON});
  await list.reply(many(8));
  const seen = p => p.choices.children.filter(c => !c.hidden).map(c => c.children[0].children[0].textContent);
  const nearestRow = 'Just the nearest address';
  // The page hides rows with the attribute, so an unset one counts as shown.
  assert.deepEqual(seen(list), ['Shop 1', 'Shop 2', 'Shop 3', 'Shop 4', nearestRow]);
  assert.equal(list.more.textContent, 'Show 4 more');
  assert.equal(list.more.hidden, false);
  list.choices.children[1].click();
  assert.deepEqual(seen(list), ['Shop 2']);
  assert.equal(list.destination.value, 'Shop 2');
  assert.match(list.status.textContent, /Filled in above/);
  assert.equal(list.more.textContent, 'Pick another');
  list.more.click();
  assert.equal(seen(list).length, 5, 'back to the short list');
  assert.equal(Element.focused, list.choices.children[1]);
  assert.equal(list.destination.value, 'Shop 2', 'the choice stays until another is picked');
  list.more.click();
  assert.equal(seen(list).length, 9);
  assert.equal(list.more.hidden, true);
  assert.equal(Element.focused, list.choices.children[4]);
  list.choices.children[7].click();
  assert.deepEqual(seen(list), ['Shop 8']);
  list.more.click();
  assert.equal(seen(list).length, 9, 'an opened list stays open');
  list.choices.children[7].click();
  list.destination.type('Shop 8');
  assert.deepEqual(seen(list), ['Shop 8'], 'unchanged text keeps the choice');
  list.destination.type('Shop');
  assert.deepEqual(seen(list), ['Shop 8'], 'shortening the name keeps Save in reach');
  assert.equal(list.choices.children[7].attributes['aria-pressed'], 'false');
  assert.match(list.status.textContent, /Changed above/);
  list.destination.type('');
  assert.equal(seen(list).length, 9, 'emptying the box opens the list again');
  assert.match(list.status.textContent, /Pick one/);
  assert.ok(list.choices.children.every(c => c.attributes['aria-pressed'] === 'false'));
  assert.equal(list.destination.value, '');
  list.choices.children[0].click();
  list.choices.children[0].click();
  assert.deepEqual(seen(list), ['Shop 1']);
  const five = setup({storage: ON});
  await five.reply(many(5));
  assert.equal(seen(five).length, 6, 'no button to hide a single row');
  assert.equal(five.more.hidden, true);

  assert.equal(setup({storage: {...ON, 'viewer-auto-lookup': 'off'}}).calls[0].mode, 'local', 'both switches are needed');
  assert.equal(setup({blocked: true}).calls[0].mode, 'local', 'blocked storage means off');

  const closed = setup({closed: true});
  closed.outside.click();
  assert.equal(closed.store.get('viewer-outside-lookup'), 'on', 'a closed year only keeps the choice');
  assert.equal(closed.calls.length, 0);

  // Local lookups come first.
  const waiting = setup({end: 'waiting', storage: ON});
  assert.equal(waiting.calls.length, 0);
  waiting.emit('end-place', 'found'); assert.equal(waiting.calls.length, 0);
  waiting.emit('end-place', 'empty'); assert.equal(waiting.calls[0].mode, 'auto');
  assert.equal(setup({end: 'found', storage: ON}).calls.length, 0);

  // Auto lookup switched off in a browser that blocks storage must still count.
  const switched = setup({end: 'waiting', storage: ON});
  switched.emit('auto-lookup', false);
  switched.emit('end-place', 'empty');
  assert.equal(switched.calls[0].mode, 'local');

  // Saved trips and known places: only a click.
  const saved = setup({automatic: 'false', storage: ON});
  saved.outside.click(); saved.outside.click(); saved.emit('auto-lookup', true); saved.emit('end-place', 'empty');
  assert.equal(saved.calls.length, 0);
  assert.equal(saved.button.hidden, false);
  saved.button.click(); saved.button.click();
  assert.deepEqual(saved.calls.map(c => c.mode), ['manual']);
  await saved.reply({error: 'A plain message.'});
  assert.equal(saved.status.textContent, 'A plain message.');
  assert.equal(saved.button.hidden, false);
  saved.button.click();
  await saved.reply({state: 'failed'});
  assert.match(saved.status.textContent, /Couldn't get map data/);
  saved.button.click();
  saved.calls.at(-1).reject(Error('network')); await tick();
  assert.match(saved.status.textContent, /Check your session/);
  saved.button.click();
  await saved.reply({state: 'ready', places: [], address: null});
  assert.match(saved.status.textContent, /Nothing mapped close by/);
  assert.equal(saved.credit.hidden, true);

  // A very long wait says so, instead of blaming the login.
  const slow = setup({storage: ON});
  for (let i = 0; i < 160; i++) { await slow.reply({state: 'downloading'}); slow.timers.pop()(); await tick(); }
  assert.equal(slow.calls.length, 160);
  assert.match(slow.status.textContent, /Still getting map data/);
  assert.equal(slow.button.hidden, false);

  // Switched on while the local check was still running.
  const race = setup();
  race.outside.click();
  assert.equal(race.calls.length, 1);
  await race.reply({state: 'missing'});
  assert.equal(race.calls.at(-1).mode, 'auto');
  console.log('Nearby places: 1 suite passed (switches, local first, polling, choices, inert text, saved trips, failures).');
}
run().catch(error => { console.error(error); process.exitCode = 1; });
