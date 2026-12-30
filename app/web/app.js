// L'interface. Dans l'app, main.cpp répond à send() ; dans un navigateur, les jeux fictifs de demo.js prennent sa place.

const app = window.webkit?.messageHandlers?.koi ?? window.chrome?.webview; // macOS et Linux, ou Windows
const send = (...words) => app.postMessage(words.join(' '));
const tell = (...words) => app && send('tell', ...words); // au jeu
const games = app ? [] : demo.games;
const $ = s => document.querySelector(s);
const icon = name => `<svg class="i" aria-hidden="true"><use href="#s-${name}"/></svg>`;
const esc = text => text.replace(/[&<>"]/g, c => `&#${c.charCodeAt()};`);
const picture = (g, mode = 'xMidYMid meet') =>
  app
    ? g.icon
      ? `<img src="art/${g.id}.jpg${g.icon === 'hd' ? '?hd' : ''}" alt="">`
      : `<div class="name">${esc(g.name)}</div>`
    : `<svg viewBox="0 0 200 200" preserveAspectRatio="${mode}" aria-hidden="true">${demo.art[g.id]}</svg>`;

const settings = [
  { name: 'Appearance', values: ['Automatic', 'Light', 'Dark'], at: 0 },
  { name: 'Menu sounds', values: ['On', 'Off'], at: 0 },
  { name: 'Confirm button', values: ['The one marked A', 'The bottom one'], at: 0 },
  { name: 'Game resolution', values: ['1080p', '1440p', '4K'], at: 0 },
  { name: 'Language', values: ['Same as the system', 'English', 'Français'], at: 0 },
  { name: 'Show FPS', values: ['No', 'Yes'], at: 0 },
];
let lang = 'en';
let name = '', // the player's, given to the games
  typed = '';
const longest = 10; // letters: what games leave room for
const letters = { en: "qwertyuiopasdfghjkl'zxcvbnm-", fr: "azertyuiopqsdfghjklmwxcvbn'-" };
let running = null,
  current = games[0]?.id,
  layer = null,
  sort = 0,
  lastTile = 'g-' + current,
  answer = null,
  back = [];
let folders = [],
  hidden = [],
  order = [],
  keys = true,
  unread = 0,
  found = app ? [] : demo.found,
  full = false,
  built = [],
  old = [],
  queue = [],
  pads = [],
  seats = { min: 1, max: 4, names: [] },
  next = null,
  opening = false,
  version = '',
  latest = null;
const playing = () => !$('#play').hidden;
const game = id => games.find(g => g.id === id);
// g.prep : absent, le jeu est prêt ; -1, il reste à le préparer ; sinon, où en est la préparation
const ready = g => g.prep === undefined;
const dated = g => old.includes(g.id) && !(g.prep >= 0); // installed, and to update
const progress = g => (queue.includes(g.id) && queue[0] !== g.id ? t('Waiting') : t('Installing {0}%', Math.floor(g.prep)));
const problems = {
  11: 'There is not enough space on your computer: it takes the size of the game, plus 8 GB.',
  12: 'Koï does not run games on this system yet: only on a Mac or on Windows for now.',
};

// ---- Sons, faits sur place
let audio;
function sound(from, to = from, time = 0.08) {
  if (settings[1].at || (!app && !navigator.userActivation?.hasBeenActive)) return;
  if (app) return send('sound', from, to, time);
  audio ??= new AudioContext();
  const o = new OscillatorNode(audio, { frequency: from }),
    v = new GainNode(audio, { gain: 0.07 }),
    t = audio.currentTime;
  o.frequency.exponentialRampToValueAtTime(to, t + time);
  v.gain.exponentialRampToValueAtTime(0.0005, t + time * 2);
  o.connect(v).connect(audio.destination);
  o.start(t);
  o.stop(t + time * 2);
}

// ---- Dessin
const badge = g =>
  g.prep >= 0
    ? `<div class="bar"><i data-w="${g.id}" style="width:${g.prep}%"></i></div><b data-t="${g.id}">${progress(g)}</b>`
    : running === g.id
      ? `<b class="run">${t(opening ? 'Opening…' : 'Running')}</b>`
      : dated(g)
        ? `<b>${t('To update')}</b>`
        : '';
const tile = (g, key) =>
  `<button class="tile" data-k="${key}-${g.id}" data-game="${g.id}" data-act="open" aria-label="${esc(g.name)}">${picture(g)}${badge(g)}</button>`;
const size = g => `${(g.bytes / 1e9).toLocaleString(lang, { maximumFractionDigits: 1 })} ${t('GB')}`;
const count = (n, one, many = one + 's') => `${n} ${t(n > 1 ? many : one)}`;
const verb = g => t(!ready(g) ? (dated(g) ? 'Update' : g.prep < 0 ? 'Install' : 'View') : running === g.id ? 'Resume' : 'Play');
const about = g =>
  g.base === false
    ? t('The game is missing: only its update is here')
    : !ready(g)
      ? g.prep < 0
        ? t(dated(g) ? 'To update before playing' : 'To install before playing for the first time')
        : t('Koï is installing this game')
      : running === g.id
        ? opening
          ? t('The game is opening. The first time, it can take a minute.')
          : t('Running')
        : app
          ? t('Version {0}', g.version) + (g.extras ? `, ${count(g.extras, 'add-on')}` : '')
          : g.played
            ? t('Last played {0}', t(g.played))
            : t('Never played');
const screens = {
  all: () => [
    t('All games'),
    `<div class="grid">${[...games]
      .sort((a, b) => (sort ? a.name.localeCompare(b.name, lang) : 0))
      .map(g => `<div>${tile(g, 'a')}<p>${esc(g.name)}</p></div>`)
      .join('')}</div>`,
    [['Y', t(sort ? 'Home screen order' : 'Sort by name'), 'sort']],
  ],
  prep() {
    const g = game(current);
    return [
      g.name,
      `<div class="split"><div class="art">${picture(g)}</div><div>${
        !(g.prep >= 0)
          ? `<h3>${t(g.problem ? 'The installation stopped' : dated(g) ? 'An update is ready' : 'To install only once')}</h3><p class="lead">${t(g.problem ?? (dated(g) ? 'It takes 5 to 15 minutes. Your saves stay as they are, and you can play something else in the meantime.' : 'Koï adapts the game to your computer. It takes 5 to 15 minutes; you can play something else in the meantime.'))}</p>
      <button class="main" data-k="p1" data-act="prepare">${t(g.problem ? 'Try again' : dated(g) ? 'Update' : 'Install the game')}</button><button class="main alt" data-k="p2" data-act="back">${t('Later')}</button>`
          : `<h3>${t('Almost ready')}</h3><p class="lead">${t(old.includes(g.id) ? 'You can play something else in the meantime. Leave Koï open.' : 'Koï is adapting the game to your computer. This is done only once, and you can play something else in the meantime. Leave Koï open.')}</p>
      <p data-t="${g.id}">${progress(g)}</p><div class="progress"><i data-w="${g.id}" style="width:${g.prep}%"></i></div>
      <button class="main" data-k="p2" data-act="back">${t('Back to my games')}</button>`
      }</div></div>`,
      [],
    ];
  },
  options() {
    const g = game(current),
      row = (k, name, value) => `<button class="line" data-k="o-${k}" data-act="${k}">${name}<em>${value}</em></button>`;
    return [
      t('Game options'),
      `<div class="split"><div class="art">${picture(g)}</div><div><h3>${esc(g.name)}</h3><p class="lead">${g.publisher ? esc(g.publisher) + '. ' : ''}${size(g)}. ${esc(about(g))}.</p>
      ${g.base !== false ? `<button class="main" data-k="o-play" data-act="launch">${verb(g)}</button>` : ''}${ready(g) && dated(g) ? `<button class="main alt" data-k="o-renew" data-act="renew">${t('Update')}</button>` : ''}${running === g.id ? `<button class="main alt" data-k="o-stop" data-act="stop">${t('Close the game')}</button>` : ''}
      ${row('first', t('Put first on the home screen'), games[0] === g ? t('Done') : '')}${row('remove', t('Remove from Koï'), '')}</div></div>`,
      [],
    ];
  },
  add() {
    const step = screens.step;
    return [
      t('Add games'),
      `<div class="list">${
        step === 0
          ? `<h3>${t('Where are your games?')}</h3><p class="lead">${t('Choose the folder that contains them. Koï finds the games, their updates and their add-ons, then takes care of the rest.')}</p><button class="main" data-k="d1" data-act="scan">${t('Choose a folder')}</button><p class="lead">${t('You also need the key file of your own console. Koï recognises it if it is in the same folder.')}</p>`
          : step === 1
            ? `<h3>${t('Looking for games')}</h3><p class="lead">${t('Koï is going through the folder.')}</p>`
            : step === 2
              ? `<h3>${count(found.length, 'new game')}</h3><p class="lead">${t('Console keys found.')}${unread ? ` ${count(unread, 'unreadable file')}${lang === 'fr' ? ' :' : ':'} ${t('damaged, or newer than your keys.')}` : ''}</p><div class="grid" style="margin-bottom:3rem">${found.map(g => `<div><div class="tile">${picture(g)}</div><p>${esc(g.name)}<br><span style="color:var(--soft)">${size(g)}</span></p></div>`).join('')}</div><button class="main" data-k="d2" data-act="take">${t('Add them')}</button>`
              : `<h3>${t(keys ? 'No new games' : 'Your console’s keys are missing')}</h3><p class="lead">${t(keys ? 'Koï reads .nsp, .nsz, .xci and .xcz files. Those in this folder are already on the home screen, or there are none.' : 'Copy your console’s prod.keys file to the folder of your games, then choose it again.')}</p><button class="main" data-k="d1" data-act="scan">${t('Choose a folder')}</button><button class="main alt" data-k="d3" data-act="back">${t('Back to the home screen')}</button>`
      }</div>`,
      [],
    ];
  },
  pads() {
    return [
      t('Controllers'),
      `<div class="list"><div class="pads">${[0, 1, 2, 3].map(i => `<div class="${i < pads.length ? '' : 'off'}">${icon('pad')}${lights(i)}${t('Player {0}', i + 1)}<br><small>${esc(pads[i] ?? t('Free'))}</small></div>`).join('')}</div>
      <p class="lead">${pads.length ? `${count(pads.length, 'controller connected', 'controllers connected')}. ${t('You can connect up to 4.')}` : t('Plug in a controller, or connect it with Bluetooth.')}</p><button class="main" data-k="c1" data-act="back">${t('All set')}</button></div>`,
      [],
    ];
  },
  seats() {
    const { min, max, names } = seats,
      short = names.length < min && min > 1;
    return [
      t('Who is playing?'),
      `<div class="list"><p class="lead">${t(max > 1 ? 'On each controller, press L and R together. The first one is player 1.' : 'Press L and R together on the controller you will play with.')}</p>
      <div class="pads seats">${Array.from({ length: max }, (_, i) => `<div class="${names[i] === undefined ? 'off' : ''}">${icon('pad')}${lights(i)}${t('Player {0}', i + 1)}<br><small>${names[i] === undefined ? '<kbd>L</kbd> + <kbd>R</kbd>' : esc(names[i]) || t('Ready')}</small></div>`).join('')}</div>
      <button class="main${short ? ' alt' : ''}" data-k="c1" data-act="seated">${short ? count(min - names.length, 'more player needed', 'more players needed') : t('All set')}</button></div>`,
      [],
    ];
  },
  settings: () => [
    t('Settings'),
    `<div class="list">${settings.map((s, i) => `<button class="line" data-k="s-${i}" data-act="set" data-i="${i}">${t(s.name)}<em>${t(s.values[s.at])}</em></button>`).join('')}<button class="line" data-k="s-full" data-act="full">${t('Full screen')}<em>${t(full ? 'Yes' : 'No')}</em></button>${folders.map((f, i) => `<button class="line" data-k="f-${i}" data-act="forget" data-i="${i}">${t('Game folder')}<em>${esc(f)}</em></button>`).join('')}${version && `<p class="lead">${t('Version {0}', version)}</p>`}</div>`,
    [],
  ],
  update: () => [
    t('Updating Koï'),
    `<div class="list"><h3>${t('Almost ready')}</h3><p class="lead">${t('Koï will close, then open again by itself. Your games and saves stay as they are.')}</p>
      <p id="updating">${t('Downloading {0}%', 0)}</p><div class="progress"><i style="width:0"></i></div>
      <button class="main" data-k="u1" data-act="back">${t('Cancel')}</button></div>`,
    [],
  ],
  name: () => [
    t('Your name'),
    `<div class="list typing"><p class="typed">${esc(typed)}<i></i></p>
      <div class="letters">${[...letters[lang], ...'éèêëàâçîïôùü'].map((c, i) => `<button data-k="l-${i}" data-act="letter">${esc(cased(c))}</button>`).join('')}</div>
      <button class="main alt" data-k="space" data-act="space">${t('Space')}</button><button class="main alt" data-k="erase" data-act="erase">${t('Erase')}</button><button class="main" data-k="named" data-act="named">${t('All set')}</button>
      <p class="lead">${t('Games that show the name of the player will use it.')}</p></div>`,
    [['Y', t('Erase'), 'erase']],
  ],
  step: 0,
};
// A capital at the start of each word
const cased = c => (/(^|[ -])$/.test(typed) ? c.toUpperCase() : c);
function type(c) {
  if (typed.length < longest && (c !== ' ' || /[^ ]$/.test(typed))) typed += cased(c);
  draw();
}
// Les manettes connectées, chacune avec ses voyants : autant d'allumés que le numéro du joueur
const lights = i => `<span class="lights">${[0, 1, 2, 3].map(n => `<i class="${n <= i ? 'lit' : ''}"></i>`).join('')}</span>`;
function showPads(names) {
  pads = names.slice(0, 4);
  const text = pads.length ? count(pads.length, 'controller connected', 'controllers connected') : t('No controller connected');
  $('#pads').innerHTML =
    pads.map((_, i) => `<span class="pad">${icon('pad')}${lights(i)}</span>`).join('') ||
    `${icon('pad')}<small>${t('No controller')}</small>`;
  $('#pads').ariaLabel = text;
  if (layer === 'pads') draw();
}
function draw() {
  const key = document.activeElement?.dataset?.k;
  $('#row').innerHTML = !games.length
    ? `<button class="tile none" data-k="none" data-act="add">${icon('add')}${t('Add games')}</button>`
    : games.map(g => tile(g, 'g')).join('') +
      `<button class="tile all" data-k="all" data-act="all" aria-label="${t('All games')}">${icon('all')}</button>`;
  $('#layer').hidden = !layer;
  $('#home').inert = !!(layer || answer || playing());
  $('#layer').inert = !!answer;
  if (layer) {
    const [title, body, keys] = screens[layer](),
      top = $('#layer .body')?.scrollTop;
    $('#layer').innerHTML =
      `<h2>${title}</h2><div class="body">${body}</div><footer><small></small><div class="keys">${keys.map(([k, t, a]) => `<button tabindex="-1" data-act="${a}"><kbd>${k}</kbd>${t}</button>`).join('')}<button tabindex="-1" data-act="back"><kbd>B</kbd>${t('Back')}</button><button tabindex="-1" data-act="ok" class="extra"><kbd>A</kbd>${t('OK')}</button></div></footer>`;
    $('#layer .body').scrollTop = top ?? 0;
  }
  focusOn(find(key));
  caption();
}
const active = () => (answer ? $('#ask') : layer ? $('#layer') : $('#home'));
const targets = () => [...active().querySelectorAll('[data-k]:not([hidden])')];
const find = key =>
  targets().find(e => e.dataset.k === key) ??
  (active() === $('#home') ? (targets().find(e => e.dataset.k === lastTile) ?? $('#row').firstElementChild) : targets()[0]);
function focusOn(e) {
  if (!e || playing()) return;
  e.focus({ preventScroll: true });
  mark();
  caption();
  if (e.closest('#row')) $('#row').scrollTo({ left: e.offsetLeft - ($('#row').clientWidth - e.offsetWidth) / 2, behavior: 'smooth' });
  else e.scrollIntoView({ block: 'nearest' });
}
// Une classe plutôt que :focus, qui disparaît quand la fenêtre n'est pas au premier plan
function mark() {
  const e = document.activeElement?.closest('[data-k]');
  if (!e) return;
  document.querySelector('.on')?.classList.remove('on');
  e.classList.add('on');
}
function caption() {
  const e = document.activeElement;
  if (!e?.closest('#home')) return;
  const g = game(e.dataset.game);
  if (e.closest('#row')) lastTile = e.dataset.k;
  if (g) current = g.id;
  $('#now h1').textContent = g ? g.name : e.dataset.k === 'all' ? t('All games') : e.dataset.k === 'none' ? t('Welcome to Koï') : '\u00a0';
  $('#now p').textContent = g
    ? about(g)
    : e.dataset.k === 'all'
      ? count(games.length, 'game')
      : e.dataset.k === 'none'
        ? t('Choose the folder with your games to start')
        : '';
  $('#verb').textContent = g ? verb(g) : t('Open');
  $('[data-act=options]').style.visibility = g ? '' : 'hidden';
  $('[data-act=close]').hidden = !g || running !== g.id;
}
function show(name) {
  back.push([layer, document.activeElement?.dataset?.k]);
  layer = name;
  $('#layer').innerHTML = '';
  draw();
}
function leaveLayer() {
  const [to, key] = back.pop() ?? [];
  layer = to ?? null;
  $('#layer').innerHTML = '';
  draw();
  focusOn(find(key));
  caption();
}
function home() {
  layer = null;
  back = [];
  draw();
}
function ask(text, yes, act) {
  // sans act, un simple message
  const from = document.activeElement?.dataset?.k;
  answer = ok => {
    answer = null;
    $('#ask').hidden = true;
    draw();
    focusOn(find(from));
    if (ok) act?.();
  };
  $('#ask').innerHTML =
    `<div><p>${esc(text)}</p><button class="main" data-k="y" data-act="yes">${yes}</button>${act ? `<button class="main alt" data-k="n" data-act="no">${t('Cancel')}</button>` : ''}</div>`;
  $('#ask').hidden = false;
  draw();
}
function launch() {
  const g = game(current);
  if (g.base === false) return ask(t('This folder only contains the update of this game. Add the game itself too.'), t('Got it'));
  if (!ready(g)) return show('prep');
  if (running && running !== g.id)
    return ask(
      t('{0} is still open. Close it to play {1}? Anything not saved will be lost.', game(running).name, g.name),
      t('Close and play'),
      () => {
        if (app) {
          next = g.id;
          return send('stop');
        }
        running = null;
        launch();
      },
    );
  const again = running && !opening;
  if (app && !running) {
    opening = true;
    send('play', `${g.id}\n${name}`);
  }
  running = g.id;
  g.played = 'today';
  games.unshift(...games.splice(games.indexOf(g), 1));
  save();
  layer = null;
  back = [];
  lastTile = 'g-' + g.id;
  sound(330, 990, 0.3);
  draw();
  $('#row').scrollLeft = 0;
  if (!app || again) enter();
}
// Le jeu à l'écran : dans l'app, son image est sous la page, qui devient transparente
function enter() {
  if (!app) $('#play').innerHTML = picture(game(running), 'xMidYMid slice');
  $('#play').innerHTML += `<button data-act="menu">${icon('home')}Menu</button><p id="fps"></p>`;
  $('#play').hidden = false;
  $('#play').className = app ? '' : 'in';
  document.body.classList.toggle('game', !!app);
  document.activeElement?.blur();
  draw();
  focusGame();
  wake(5000);
}
function hideGame() {
  $('#play').hidden = true;
  $('#play').innerHTML = '';
  document.body.classList.remove('game');
}
// Le jeu se repose quand le joueur est ailleurs
const focusGame = () => tell('focus', playing() && document.hasFocus() ? 1 : 0);
// Le bouton Menu se montre au début et quand la souris bouge
let asleep;
function wake(time = 2500) {
  $('#play').classList.add('awake');
  clearTimeout(asleep);
  asleep = setTimeout(() => $('#play').classList.remove('awake'), time);
}

const acts = {
  menu: leave,
  ok: () => (document.activeElement?.closest('[data-k]') ?? find())?.click(),
  open(e) {
    current = e.dataset.game;
    launch();
  },
  launch,
  renew: () => (running === current ? ask(t('Close this game first, then update it.'), t('Got it')) : show('prep')),
  prepare() {
    const g = game(current);
    g.prep = 0;
    delete g.problem;
    queue.push(g.id);
    if (queue.length === 1) send('prepare', g.id);
    draw();
  },
  all: () => show('all'),
  pads: () => show('pads'),
  settings: () => show('settings'),
  options: () => show('options'),
  add() {
    screens.step = 0;
    show('add');
  },
  scan() {
    if (app) return send('choose-folder', `${t('Choose the folder that contains your games')}\n${t('Choose')}`);
    screens.step = 1;
    draw();
    setTimeout(() => {
      screens.step = found.length ? 2 : 3;
      if (layer === 'add') draw();
    }, 1100);
  },
  take() {
    const [first] = found;
    games.splice(app ? games.length : 1, 0, ...found.splice(0));
    lastTile = 'g-' + first.id;
    save();
    home();
  },
  me() {
    typed = name;
    show('name');
  },
  letter: e => type(e.textContent),
  space: () => type(' '),
  erase() {
    typed = typed.slice(0, -1);
    draw();
  },
  named() {
    name = typed.trim();
    save();
    greet();
    leaveLayer();
  },
  update: () =>
    running || queue.length
      ? ask(t(running ? 'Close your game first, then update Koï.' : 'Wait for the installation to end, then update Koï.'), t('Got it'))
      : ask(t('Koï {0} is available. It takes a minute, and your games and saves stay as they are.', latest), t('Update'), () => {
          if (navigator.userAgent.includes('Linux')) return send('site'); // Flatpak keeps an app from replacing itself
          show('update');
          send('update', latest);
        }),
  quit: () =>
    ask(t(queue.length ? 'Quit Koï? The installation in progress will have to be started again.' : 'Quit Koï?'), t('Quit'), () =>
      app ? send('quit') : ask(t('In the app, the window would close here.'), t('Got it')),
    ),
  back() {
    sound(520, 390);
    if (answer) return answer(false);
    if (!layer) return;
    if (layer === 'seats') return tell('cancel');
    if (layer === 'update') send('update-stop');
    leaveLayer();
  },
  seated: () => tell('ok'),
  yes: () => answer(true),
  no: () => answer(false),
  close: () => running && ask(t('Close {0}? Anything not saved will be lost.', game(running).name), t('Close the game'), acts.stop),
  stop() {
    if (app) return send('stop');
    running = null;
    draw();
  },
  sort() {
    sort = 1 - sort;
    draw();
  },
  first() {
    const g = game(current);
    games.unshift(...games.splice(games.indexOf(g), 1));
    save();
    draw();
  },
  remove: () =>
    ask(t('Remove {0} from Koï? The game’s file and your saves stay in place.', game(current).name), t('Remove'), () => {
      if (running === current) running = null;
      games.splice(games.indexOf(game(current)), 1);
      hidden.push(current);
      save();
      current = games[0]?.id;
      lastTile = 'g-' + current;
      home();
    }),
  set(e) {
    const s = settings[e.dataset.i],
      before = lang;
    s.at = (s.at + 1) % s.values.length;
    theme();
    speak();
    if (app && lang !== before && folders.length) send('scan', folders.join('\n')); // the games' own names
    define();
    save();
  },
  forget: e =>
    ask(t('Stop using the folder {0}? Nothing is deleted.', folders[e.dataset.i]), t('Stop using it'), () => {
      folders.splice(e.dataset.i, 1);
      save();
      send('scan', folders.join('\n'));
    }),
  full: () =>
    app
      ? send('fullscreen', full ? 'off' : 'on')
      : document.fullscreenElement
        ? document.exitFullscreen()
        : document.documentElement.requestFullscreen?.().catch(() => {}),
};
document.addEventListener('fullscreenchange', () => {
  full = !!document.fullscreenElement;
  if (layer === 'settings') draw();
});

function theme() {
  document.documentElement.dataset.theme = ['', 'light', 'dark'][settings[0].at];
}

const greet = () => {
  $('#who').textContent = name || t('Player {0}', 1);
};

// The chosen language, else the system's if Koï has it, else English
function speak() {
  const system = navigator.language.slice(0, 2);
  lang = ['', 'en', 'fr'][settings[4].at] || (words[system] ? system : 'en');
  document.documentElement.lang = lang;
  for (const e of document.querySelectorAll('[data-say]')) {
    e.dataset.say ||= e.textContent; // the English, which the first translation replaces
    e.textContent = t(e.dataset.say);
  }
  greet();
  $('#online').ariaLabel = t('Connected');
  showPads(pads);
  if (app) send('language', [lang, t('Hide Koï'), t('Full Screen'), t('Quit Koï')].join('\n'));
  draw();
}

// The engine's RES_*: once the console's 1080 lines, 1440, twice
const define = () => running && tell('res', [1, 13, 2][settings[3].at]);

// ---- L'app : ce qu'elle garde, et ses réponses
function save() {
  if (!app) return;
  order = games.map(g => g.id);
  send('save', JSON.stringify({ name, folders, hidden, order, full, settings: Object.fromEntries(settings.map(s => [s.name, s.at])) }));
}
function state(g) {
  if (!queue.includes(g.id)) g.prep = built.includes(g.id) ? undefined : (g.prep ?? -1);
}
window.koi = {
  start(kept, own) {
    version = own;
    try {
      ({ name = '', folders = [], hidden = [], order = [], full = false } = JSON.parse(kept));
      for (const s of settings) s.at = JSON.parse(kept).settings?.[s.name] ?? JSON.parse(kept).settings?.[words.fr[s.name]] ?? 0;
    } catch {
      /* premier lancement */
    }
    theme();
    speak();
    if (full) send('fullscreen', 'on');
    if (folders.length) send('scan', folders.join('\n'));
  },
  cover(id) {
    // la grande pochette vient d'arriver
    for (const g of [...games, ...found]) if (g.id === id) g.icon = 'hd';
    document.querySelectorAll(`img[src^="art/${id}"]`).forEach(i => {
      i.src = `art/${id}.jpg?hd`;
    });
  },
  update(version) {
    latest = version;
    $('[data-act=update]').hidden = false;
  },
  updating(percent) {
    if (layer !== 'update') return;
    if (percent < 0) {
      leaveLayer();
      return ask(
        t('Koï could not be updated. Check your internet connection, or get the new version from its site.'),
        t('Open its site'),
        () => send('site'),
      );
    }
    $('#updating').textContent = percent < 100 ? t('Downloading {0}%', percent) : t('Koï is about to open again');
    $('#layer .progress i').style.width = percent + '%';
  },
  pads: showPads,
  // Le jeu demande qui joue. Il lit lui-même les manettes, et envoie « seats <min> <max> », puis un nom par joueur
  seats(line) {
    const [head, ...names] = line.split('\t'),
      [, min, max] = head.split(' ').map(Number);
    if (names.length > (layer === 'seats' ? seats.names.length : 0)) sound(520 + 130 * names.length);
    seats = { min, max, names };
    if (answer) answer(false);
    if (layer === 'seats') return draw();
    hideGame();
    show('seats');
  },
  seated() {
    if (layer !== 'seats') return;
    sound(660, 1320, 0.2);
    leaveLayer();
    enter();
  },
  prepared(ids, dates) {
    built = ids;
    old = dates;
    for (const g of [...games, ...found]) state(g);
    draw();
  },
  progress(id, line) {
    const g = game(id),
      { frac } = JSON.parse(line);
    if (!g) return;
    g.prep = Math.min(99, frac * 100);
    advance(g);
  },
  done(id, code) {
    const g = game(id);
    queue.shift();
    if (g) {
      g.prep = -1;
      state(g); // after a failed update, the game stays as it was
      if (code) g.problem = problems[code] ?? 'Koï could not install this game.';
    }
    if (!code) {
      sound(660, 1320, 0.3);
      if (layer === 'prep' && current === id) {
        if (back.at(-1)?.[0] === 'options') leaveLayer();
        else layer = 'options';
      }
    }
    draw();
    if (queue.length) send('prepare', queue[0]);
  },
  opened() {
    opening = false;
    define();
    if (answer) answer(false);
    layer = null;
    back = [];
    enter();
  },
  fps(n) {
    if (playing()) $('#fps').textContent = settings[5].at ? `${n} FPS` : '';
  },
  menu: () => playing() && leave(),
  ended() {
    hideGame();
    if (layer === 'seats') leaveLayer();
    running = null;
    opening = false;
    draw();
    if (next) {
      current = next;
      next = null;
      launch();
    }
  },
  fullscreen(on) {
    full = on;
    save();
    draw();
  },
  chosen(folder) {
    if (!folders.includes(folder)) folders.push(folder);
    hidden = []; // choisir à nouveau un dossier ramène les jeux retirés
    screens.step = 1;
    draw();
    send('scan', folders.join('\n'));
  },
  found(library) {
    ({ keys, unread } = library);
    for (const g of library.games) state(Object.assign(g, { prep: game(g.id)?.prep, problem: game(g.id)?.problem }));
    const place = g => order.indexOf(g.id) + 1 || Infinity,
      seen = library.games.filter(g => !hidden.includes(g.id));
    if (layer === 'add') {
      found = seen.filter(g => !game(g.id));
      screens.step = found.length ? 2 : 3;
      save();
    } else {
      games.splice(0, games.length, ...seen.sort((a, b) => place(a) - place(b) || 0));
      if (!game(current)) {
        current = games[0]?.id;
        lastTile = 'g-' + current;
      }
    }
    draw();
  },
};

function leave() {
  hideGame();
  focusGame();
  sound(660, 330, 0.15);
  draw();
  focusOn(find(lastTile));
}

// ---- Souris, clavier, manette : les trois passent par les mêmes actions
document.addEventListener('click', event => {
  const e = event.target.closest('[data-act]');
  if (playing()) return e && leave();
  if (!e) return focusOn(find(document.activeElement?.dataset?.k ?? lastTile));
  if (e.dataset.k) focusOn(e); // WebKit ne le fait pas sur un clic
  if (!['ok', 'back'].includes(e.dataset.act)) sound(740, 1040);
  acts[e.dataset.act](e);
});
// Garde le curseur en place quand on clique sur un bouton de la barre du bas
document.addEventListener('mousedown', event => {
  if (!event.target.closest('[data-k]')) event.preventDefault();
});
document.addEventListener('mousemove', event => {
  if (playing()) return wake();
  const e = event.target.closest?.('[data-k]');
  if (e && e !== document.activeElement && (event.movementX || event.movementY)) {
    e.focus({ preventScroll: true });
  }
});
document.addEventListener('contextmenu', event => {
  if (playing()) return event.preventDefault();
  const e = event.target.closest('[data-game]');
  if (e) {
    event.preventDefault();
    current = e.dataset.game;
    show('options');
  }
});
document.addEventListener('focusin', () => {
  mark();
  caption();
});

function move(x, y) {
  if (playing()) return;
  const from = document.activeElement?.closest('[data-k]');
  if (!from || !active().contains(from)) return focusOn(find());
  if (y && from.closest('nav, header') && y < 0 === !!from.closest('nav')) return (sound(560), focusOn(find(lastTile)));
  if (y > 0 && from.closest('#row')) return (sound(560), focusOn(targets().find(e => e.dataset.k === 'n1')));
  const box = e => {
      const r = e.getBoundingClientRect();
      return [r.x + r.width / 2, r.y + r.height / 2];
    },
    [fx, fy] = box(from);
  const group = e => e.closest('#row, nav, header');
  const best = targets()
    .filter(e => e !== from && (!x || group(e) === group(from)))
    .map(e => {
      const [ex, ey] = box(e),
        along = (ex - fx) * x + (ey - fy) * y,
        across = Math.abs(x ? ey - fy : ex - fx);
      return { e, along, score: along + across * 2, across };
    })
    .filter(o => o.along > 4 && (!x || o.across < o.along))
    .sort((a, b) => a.score - b.score)[0];
  if (best) {
    sound(560);
    focusOn(best.e);
  }
}
const press = {
  A: () => !playing() && acts.ok(),
  B: () => !playing() && acts.back(),
  Y() {
    if (playing() || answer) return;
    if (layer === 'all') acts.sort();
    else if (layer === 'name') acts.erase();
    else if (!layer && document.activeElement?.dataset.game) acts.options();
  },
  X: () => !playing() && !answer && !layer && acts.close(),
  Home() {
    if (playing()) leave();
    else if (answer) answer(false);
    else if (layer === 'seats') acts.back();
    else home();
  },
};
// Les touches du jeu, par leur place sur le clavier : leur numéro USB, celui qu'attend le moteur
const codes = { Enter: 40, Backspace: 42, ArrowRight: 79, ArrowLeft: 80, ArrowDown: 81, ArrowUp: 82, Numpad0: 98 };
const usb = code =>
  codes[code] ??
  (/^Key[A-Z]$/.test(code)
    ? code.charCodeAt(3) - 61
    : /^Digit[1-9]$/.test(code)
      ? 29 + +code[5]
      : /^Numpad[1-9]$/.test(code)
        ? 88 + +code[6]
        : 0);
document.addEventListener('keyup', event => app && playing() && usb(event.code) && tell('key', usb(event.code), 0));
for (const change of ['focus', 'blur']) addEventListener(change, () => playing() && focusGame());
document.addEventListener('keydown', event => {
  if (event.metaKey || event.ctrlKey || event.altKey) return;
  if (app && playing() && event.key !== 'Escape') {
    event.preventDefault();
    if (usb(event.code) && !event.repeat) tell('key', usb(event.code), 1);
    return;
  }
  if (layer === 'name' && !answer && (event.key === 'Backspace' || /^[\p{Script=Latin} '’-]$/u.test(event.key))) {
    event.preventDefault();
    event.key === 'Backspace' ? acts.erase() : type(event.key.replace('’', "'"));
    return focusOn(find('named')); // so that Enter ends
  }
  const arrow = { ArrowLeft: [-1, 0], ArrowRight: [1, 0], ArrowUp: [0, -1], ArrowDown: [0, 1] }[event.key];
  const name = { Enter: 'A', ' ': 'A', Escape: playing() ? 'Home' : 'B', Backspace: 'B', y: 'Y', x: 'X', h: 'Home' }[event.key];
  if (!arrow && !name) return;
  event.preventDefault();
  if (arrow) move(...arrow);
  else if (!event.repeat) press[name]();
});

const held = {};
function readPads(now) {
  requestAnimationFrame(readPads);
  if (app && (playing() || !document.hasFocus())) return; // la manette est au jeu
  const all = [...navigator.getGamepads()].filter(Boolean),
    on = {};
  for (const p of all) {
    // La disposition standard va par position : le bouton marqué A est à droite sur une manette Nintendo, en bas sur les autres
    const nintendo = /nintendo|057e|joy-con|switch/i.test(p.id),
      b = i => p.buttons[i]?.pressed,
      right = nintendo && !settings[2].at;
    on.A ||= b(right ? 1 : 0);
    on.B ||= b(right ? 0 : 1);
    on.Y ||= b(nintendo ? 2 : 3);
    on.X ||= b(nintendo ? 3 : 2);
    on.Home ||= b(16);
    on.l ||= b(14) || p.axes[0] < -0.6;
    on.r ||= b(15) || p.axes[0] > 0.6;
    on.u ||= b(12) || p.axes[1] < -0.6;
    on.d ||= b(13) || p.axes[1] > 0.6;
  }
  for (const k of ['A', 'B', 'X', 'Y', 'Home', 'l', 'r', 'u', 'd']) {
    if (!on[k]) {
      delete held[k];
      continue;
    }
    if (layer === 'seats') {
      held[k] = now + 400; // les manettes sont au jeu, qui dit la suite
      continue;
    }
    const way = { l: [-1, 0], r: [1, 0], u: [0, -1], d: [0, 1] }[k];
    if (held[k] === undefined) {
      held[k] = now + 400;
      way ? move(...way) : press[k]();
    } else if (way && now > held[k]) {
      held[k] = now + 110;
      move(...way);
    }
  }
  if (!app && all.length !== pads.length) showPads(all.map(p => p.id.replace(/ \(.*/, '')));
}
requestAnimationFrame(readPads);

function tick() {
  $('#clock').textContent = new Date().toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
  const g = !app && games.find(g => !ready(g)); // une préparation à la fois
  if (!g) return;
  g.prep += 0.8;
  if (g.prep >= 100) {
    delete g.prep;
    if (layer === 'prep' && current === g.id) layer = 'options';
    if (!playing()) draw();
    return;
  }
  advance(g);
}
function advance(g) {
  for (const e of document.querySelectorAll(`[data-w="${g.id}"]`)) e.style.width = g.prep + '%';
  for (const e of document.querySelectorAll(`[data-t="${g.id}"]`)) e.textContent = progress(g);
}
for (const change of ['online', 'offline'])
  addEventListener(change, () => {
    $('#online').style.visibility = navigator.onLine ? '' : 'hidden';
  });
speak();
if (!app) $('#note').textContent = t('Mock-up, made-up games');
tick();
setInterval(tick, 1000);
if (app) send('ready');
