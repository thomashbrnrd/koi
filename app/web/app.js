// L'interface. Dans l'app, main.cpp répond à send() ; dans un navigateur, les jeux fictifs de demo.js prennent sa place.

const app = window.webkit?.messageHandlers?.koi;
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
  { name: 'Apparence', values: ['Automatique', 'Claire', 'Sombre'], at: 0 },
  { name: 'Sons du menu', values: ['Activés', 'Coupés'], at: 0 },
  { name: 'Bouton de validation', values: ['Celui marqué A', 'Celui du bas'], at: 0 },
  { name: 'Définition des jeux', values: ['1080p, plus fluide', '4K, plus nette'], at: 0 },
];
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
  queue = [],
  pads = [],
  seats = { min: 1, max: 4, names: [] },
  next = null,
  opening = false;
const playing = () => !$('#play').hidden;
const game = id => games.find(g => g.id === id);
// g.prep : absent, le jeu est prêt ; -1, il reste à le préparer ; sinon, où en est la préparation
const ready = g => g.prep === undefined;
const progress = g => (queue.includes(g.id) && queue[0] !== g.id ? 'En attente' : `Installation ${Math.floor(g.prep)} %`);
const problems = {
  11: 'Il n’y a pas assez de place sur ton Mac : il faut la taille du jeu, plus 3 Go.',
};

// ---- Sons, faits sur place
let audio;
function sound(from, to = from, time = 0.08) {
  if (settings[1].at || (!app && !navigator.userActivation?.hasBeenActive)) return;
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
      ? `<b class="run">${opening ? 'Ouverture…' : 'En cours'}</b>`
      : '';
const tile = (g, key) =>
  `<button class="tile" data-k="${key}-${g.id}" data-game="${g.id}" data-act="open" aria-label="${esc(g.name)}">${picture(g)}${badge(g)}</button>`;
const size = g => g.size ?? (g.bytes / 1e9).toLocaleString('fr', { maximumFractionDigits: 1 }) + ' Go';
const count = (n, one, many = one + 's') => `${n} ${n > 1 ? many : one}`;
const verb = g => (!ready(g) ? (g.prep < 0 ? 'Installer' : 'Voir') : running === g.id ? 'Reprendre' : 'Jouer');
const about = g =>
  g.base === false
    ? 'Il manque le jeu : seule sa mise à jour est là'
    : !ready(g)
      ? g.prep < 0
        ? 'À installer avant la première partie'
        : 'Koï installe ce jeu'
      : running === g.id
        ? opening
          ? 'Le jeu s’ouvre. La première fois, cela peut prendre une minute.'
          : 'En cours'
        : app
          ? `Version ${g.version}` + (g.extras ? `, ${count(g.extras, 'extension')}` : '')
          : g.played
            ? `Dernière partie ${g.played}`
            : 'Jamais lancé';
const screens = {
  all: () => [
    'Tous les jeux',
    `<div class="grid">${[...games]
      .sort((a, b) => (sort ? a.name.localeCompare(b.name, 'fr') : 0))
      .map(g => `<div>${tile(g, 'a')}<p>${esc(g.name)}</p></div>`)
      .join('')}</div>`,
    [['Y', sort ? 'Ordre de l’accueil' : 'Trier par nom', 'sort']],
  ],
  prep() {
    const g = game(current);
    return [
      g.name,
      `<div class="split"><div class="art">${picture(g)}</div><div>${
        g.prep < 0
          ? `<h3>${g.problem ? 'L’installation s’est arrêtée' : 'À installer une seule fois'}</h3><p class="lead">${esc(g.problem ?? 'Koï adapte le jeu à ton ordinateur. Compte de 5 à 10 minutes ; tu peux jouer à autre chose pendant ce temps.')}</p>
      <button class="main" data-k="p1" data-act="prepare">${g.problem ? 'Réessayer' : 'Installer le jeu'}</button><button class="main alt" data-k="p2" data-act="back">Plus tard</button>`
          : `<h3>Bientôt prêt</h3><p class="lead">Koï adapte le jeu à ton ordinateur. C’est à faire une seule fois, et tu peux jouer à autre chose pendant ce temps. Laisse Koï ouvert.</p>
      <p data-t="${g.id}">${progress(g)}</p><div class="progress"><i data-w="${g.id}" style="width:${g.prep}%"></i></div>
      <button class="main" data-k="p2" data-act="back">Revenir à mes jeux</button>`
      }</div></div>`,
      [],
    ];
  },
  options() {
    const g = game(current),
      row = (k, name, value) => `<button class="line" data-k="o-${k}" data-act="${k}">${name}<em>${value}</em></button>`;
    return [
      'Options du jeu',
      `<div class="split"><div class="art">${picture(g)}</div><div><h3>${esc(g.name)}</h3><p class="lead">${g.publisher ? esc(g.publisher) + '. ' : ''}${size(g)}. ${esc(about(g))}.</p>
      ${g.base !== false ? `<button class="main" data-k="o-play" data-act="launch">${verb(g)}</button>` : ''}${running === g.id ? '<button class="main alt" data-k="o-stop" data-act="stop">Fermer le jeu</button>' : ''}
      ${row('first', 'Mettre en premier sur l’accueil', games[0] === g ? 'C’est fait' : '')}${row('remove', 'Retirer de Koï', '')}</div></div>`,
      [],
    ];
  },
  add() {
    const step = screens.step;
    return [
      'Ajouter des jeux',
      `<div class="list">${
        step === 0
          ? `<h3>Où sont tes jeux ?</h3><p class="lead">Choisis le dossier qui les contient. Koï trouve les jeux, leurs mises à jour et leurs extensions, puis s’occupe du reste.</p><button class="main" data-k="d1" data-act="scan">Choisir un dossier</button><p class="lead">Il te faudra aussi le fichier de clés de ta propre console. Koï le reconnaît s’il est dans le même dossier.</p>`
          : step === 1
            ? '<h3>Recherche des jeux</h3><p class="lead">Koï parcourt le dossier.</p>'
            : step === 2
              ? `<h3>${count(found.length, 'nouveau jeu', 'nouveaux jeux')}</h3><p class="lead">Clés de la console trouvées.${unread ? ` ${count(unread, 'fichier illisible', 'fichiers illisibles')} : abîmé, ou plus récent que tes clés.` : ''}</p><div class="grid" style="margin-bottom:3rem">${found.map(g => `<div><div class="tile">${picture(g)}</div><p>${esc(g.name)}<br><span style="color:var(--soft)">${size(g)}</span></p></div>`).join('')}</div><button class="main" data-k="d2" data-act="take">Les ajouter</button>`
              : `<h3>${keys ? 'Aucun nouveau jeu' : 'Il manque les clés de ta console'}</h3><p class="lead">${keys ? 'Koï lit les fichiers .nsp. Ceux de ce dossier sont déjà sur l’accueil, ou il n’y en a pas.' : 'Copie le fichier prod.keys de ta console dans le dossier de tes jeux, puis choisis-le à nouveau.'}</p><button class="main" data-k="d1" data-act="scan">Choisir un dossier</button><button class="main alt" data-k="d3" data-act="back">Retour à l’accueil</button>`
      }</div>`,
      [],
    ];
  },
  pads() {
    return [
      'Manettes',
      `<div class="list"><div class="pads">${[0, 1, 2, 3].map(i => `<div class="${i < pads.length ? '' : 'off'}">${icon('pad')}${lights(i)}Joueur ${i + 1}<br><small>${esc(pads[i] ?? 'Libre')}</small></div>`).join('')}</div>
      <p class="lead">${pads.length ? `${count(pads.length, 'manette connectée', 'manettes connectées')}. Tu peux en connecter jusqu’à 4.` : 'Branche une manette, ou connecte-la en Bluetooth.'}</p><button class="main" data-k="c1" data-act="back">C’est bon</button></div>`,
      [],
    ];
  },
  seats() {
    const { min, max, names } = seats,
      short = names.length < min && min > 1;
    return [
      'Qui joue ?',
      `<div class="list"><p class="lead">${max > 1 ? 'Sur chaque manette, appuie sur L et R en même temps. Le premier est le joueur 1.' : 'Appuie sur L et R en même temps sur la manette qui joue.'}</p>
      <div class="pads seats">${Array.from({ length: max }, (_, i) => `<div class="${names[i] === undefined ? 'off' : ''}">${icon('pad')}${lights(i)}Joueur ${i + 1}<br><small>${names[i] === undefined ? '<kbd>L</kbd> + <kbd>R</kbd>' : esc(names[i]) || 'Prêt'}</small></div>`).join('')}</div>
      <button class="main${short ? ' alt' : ''}" data-k="c1" data-act="seated">${short ? `Encore ${count(min - names.length, 'joueur', 'joueurs')}` : 'C’est bon'}</button></div>`,
      [],
    ];
  },
  settings: () => [
    'Réglages',
    `<div class="list">${settings.map((s, i) => `<button class="line" data-k="s-${i}" data-act="set" data-i="${i}">${s.name}<em>${s.values[s.at]}</em></button>`).join('')}<button class="line" data-k="s-full" data-act="full">Plein écran<em>${full ? 'Activé' : 'Coupé'}</em></button>${folders.map((f, i) => `<button class="line" data-k="f-${i}" data-act="forget" data-i="${i}">Dossier de jeux<em>${esc(f)}</em></button>`).join('')}</div>`,
    [],
  ],
  step: 0,
};
// Les manettes connectées, chacune avec ses voyants : autant d'allumés que le numéro du joueur
const lights = i => `<span class="lights">${[0, 1, 2, 3].map(n => `<i class="${n <= i ? 'lit' : ''}"></i>`).join('')}</span>`;
function showPads(names) {
  pads = names.slice(0, 4);
  const text = pads.length ? count(pads.length, 'manette connectée', 'manettes connectées') : 'Aucune manette connectée';
  $('#pads').innerHTML =
    pads.map((_, i) => `<span class="pad">${icon('pad')}${lights(i)}</span>`).join('') || `${icon('pad')}<small>Aucune manette</small>`;
  $('#pads').ariaLabel = text;
  if (layer === 'pads') draw();
}
function draw() {
  const key = document.activeElement?.dataset?.k;
  $('#row').innerHTML = !games.length
    ? `<button class="tile none" data-k="none" data-act="add">${icon('add')}Ajouter des jeux</button>`
    : games.map(g => tile(g, 'g')).join('') +
      `<button class="tile all" data-k="all" data-act="all" aria-label="Tous les jeux">${icon('all')}</button>`;
  $('#layer').hidden = !layer;
  $('#home').inert = !!(layer || answer || playing());
  $('#layer').inert = !!answer;
  if (layer) {
    const [title, body, keys] = screens[layer](),
      top = $('#layer .body')?.scrollTop;
    $('#layer').innerHTML =
      `<h2>${title}</h2><div class="body">${body}</div><footer><small></small><div class="keys">${keys.map(([k, t, a]) => `<button tabindex="-1" data-act="${a}"><kbd>${k}</kbd>${t}</button>`).join('')}<button tabindex="-1" data-act="back"><kbd>B</kbd>Retour</button><button tabindex="-1" data-act="ok" class="extra"><kbd>A</kbd>Valider</button></div></footer>`;
    $('#layer .body').scrollTop = top ?? 0;
  }
  focusOn(find(key));
  caption();
}
const active = () => (answer ? $('#ask') : layer ? $('#layer') : $('#home'));
const targets = () => [...active().querySelectorAll('[data-k]')];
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
  $('#now h1').textContent = g
    ? g.name
    : e.dataset.k === 'all'
      ? 'Tous les jeux'
      : e.dataset.k === 'none'
        ? 'Bienvenue dans Koï'
        : '\u00a0';
  $('#now p').textContent = g
    ? about(g)
    : e.dataset.k === 'all'
      ? count(games.length, 'jeu', 'jeux')
      : e.dataset.k === 'none'
        ? 'Choisis le dossier de tes jeux pour commencer'
        : '';
  $('#verb').textContent = g ? verb(g) : 'Ouvrir';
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
    `<div><p>${esc(text)}</p><button class="main" data-k="y" data-act="yes">${yes}</button>${act ? '<button class="main alt" data-k="n" data-act="no">Annuler</button>' : ''}</div>`;
  $('#ask').hidden = false;
  draw();
}
function launch() {
  const g = game(current);
  if (g.base === false) return ask('Ce dossier ne contient que la mise à jour de ce jeu. Ajoute aussi le jeu lui-même.', 'Compris');
  if (!ready(g)) return show('prep');
  if (running && running !== g.id)
    return ask(
      `${game(running).name} est encore ouvert. Le fermer pour lancer ${g.name} ? Ce qui n’est pas sauvegardé sera perdu.`,
      'Fermer et jouer',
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
    send('play', g.id);
  }
  running = g.id;
  g.played = 'aujourd’hui';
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
  $('#play').innerHTML += `<button data-act="menu">${icon('home')}Menu</button>`;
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
    if (app) return send('choose-folder');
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
  me: () => ask('Tu pourras bientôt choisir ici le joueur, avec ses propres sauvegardes.', 'Compris'),
  quit: () =>
    ask(queue.length ? 'Quitter Koï ? La préparation en cours sera à relancer.' : 'Quitter Koï ?', 'Quitter', () =>
      app ? send('quit') : ask('Dans l’app, la fenêtre se fermerait ici.', 'Compris'),
    ),
  back() {
    sound(520, 390);
    if (answer) return answer(false);
    if (!layer) return;
    if (layer === 'seats') return tell('cancel');
    leaveLayer();
  },
  seated: () => tell('ok'),
  yes: () => answer(true),
  no: () => answer(false),
  close: () => running && ask(`Fermer ${game(running).name} ? Ce qui n’est pas sauvegardé sera perdu.`, 'Fermer le jeu', acts.stop),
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
    ask(`Retirer ${game(current).name} de Koï ? Le fichier du jeu et tes sauvegardes restent en place.`, 'Retirer', () => {
      if (running === current) running = null;
      games.splice(games.indexOf(game(current)), 1);
      hidden.push(current);
      save();
      current = games[0]?.id;
      lastTile = 'g-' + current;
      home();
    }),
  set(e) {
    const s = settings[e.dataset.i];
    s.at = (s.at + 1) % s.values.length;
    theme();
    define();
    save();
    draw();
  },
  forget: e =>
    ask(`Ne plus utiliser le dossier ${folders[e.dataset.i]} ? Rien n’est effacé.`, 'Ne plus l’utiliser', () => {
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

// 1 : les 1080 lignes de la console ; 0 : celles de la fenêtre, donc 4K sur un écran 4K
const define = () => running && tell('res', settings[3].at ? 0 : 1);

// ---- L'app : ce qu'elle garde, et ses réponses
function save() {
  if (!app) return;
  order = games.map(g => g.id);
  send('save', JSON.stringify({ folders, hidden, order, full, settings: Object.fromEntries(settings.map(s => [s.name, s.at])) }));
}
function state(g) {
  g.prep = built.includes(g.id) ? undefined : (g.prep ?? -1);
}
window.koi = {
  start(kept) {
    try {
      ({ folders = [], hidden = [], order = [], full = false } = JSON.parse(kept));
      for (const s of settings) s.at = JSON.parse(kept).settings?.[s.name] ?? 0;
    } catch {
      /* premier lancement */
    }
    theme();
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
  prepared(ids) {
    built = ids;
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
    if (g && code) {
      g.prep = -1;
      g.problem = problems[code] ?? 'Koï n’a pas réussi à installer ce jeu.';
    } else {
      sound(660, 1320, 0.3);
      if (layer === 'prep' && current === id) layer = 'options';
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
  $('#clock').textContent = new Date().toLocaleTimeString('fr', { hour: '2-digit', minute: '2-digit' });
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
if (!app) $('#note').textContent = 'Maquette, jeux fictifs';
draw();
tick();
setInterval(tick, 1000);
if (app) send('ready');
