/* Native radios retain keyboard navigation and a no-script clear choice. */
(() => {
  'use strict';
  const choices = Array.from(document.querySelectorAll('.purpose-choices input'));
  const none = choices.find(input => input.value === '');
  let selected;
  // Saving and moving on needs a purpose; without one the trip isn't finished.
  const next = document.querySelector('[data-needs-purpose]');
  function update() {
    selected = (choices.find(choice => choice.checked) || {}).value;
    if (next) next.disabled = !selected;
  }
  update();
  choices.forEach(input => {
    input.addEventListener('click', () => {
      if (input.value && selected === input.value && none) none.checked = true;
      update();
    });
    input.addEventListener('change', update);
  });
})();

/* Places saved on earlier trips. The server fills in a single match; several
   are offered as buttons. Either way nothing is saved until Save. */
(() => {
  'use strict';
  const known = document.getElementById('known-place');
  const others = document.getElementById('other-places');
  const destination = document.getElementById('destination');
  if (!known || !others || !destination) return;
  const buttons = Array.from(known.querySelectorAll('[data-place]'));
  buttons.forEach(button => button.addEventListener('click', () => {
    destination.value = button.dataset.place;
    destination.dispatchEvent(new Event('input'));
  }));
  destination.addEventListener('input', () => buttons.forEach(button =>
    button.setAttribute('aria-pressed', String(button.dataset.place === destination.value))));
  const change = document.getElementById('other-place');
  // Without JavaScript the other suggestions simply stay on the page.
  others.hidden = true;
  change.hidden = false;
  change.addEventListener('click', () => {
    others.hidden = false;
    change.hidden = true;
    destination.focus();
    destination.select();
  });
})();
