// The page as one program's own (refactor/40-display.md, section 4.1): no toolbar and no terminal, the
// program's window as large as the page (desktop.mjs, `zoom`), a cover until it runs, and a menu that
// keeps out of its way. What it says of the program is the site's (site.json's `app`); the few words
// around it are here, in the program's language.
//
//   "app": {
//     "name": "…", "note": "…", "lang": "zh",
//     "starts": [{"id": "map", "name": "…", "note": "…", "query": "restore=…&gui=x", "poster": "app/map.jpg"}],
//     "keys": [{"keys": ["Alt"], "does": "…"}],
//     "inputMethod": "on",   // on for a program that takes text and does not say where; 'auto' without it
//     "warm": {"rate": 10, "seconds": 25, "most": 60}
//   }
//
// `starts` are the ways in, the first the usual one: `query` is what the page's address would say, and
// the address then needs ?start=ID only (startOf). `warm` is for a program that draws all the time: the
// cover stays until it shows `rate` frames a second, which takes about `seconds`, and `most` at most, not
// counting how long the snapshot it starts from takes to come; without it the cover goes with the first
// frame.
//
// page.mjs makes it and tells it what happens (the methods below); it touches the session only through
// what it was given: {audio, screen, log}.

const WORDS = {
  en: {
    play: 'Play', full: 'Play full screen', window: 'Play in the window', soon: 'Starting…', wait: 'It opens as soon as it is ready',
    loading: 'Loading', left: s => `about ${s} s to go`, almost: 'almost there', ready: 'Ready',
    now: 'Enter now', slow: 'slower than usual', got: (have, all) => `${have} of ${all} MB`, minutes: m => `about ${m} min to go`,
    still: 'the program goes on as it comes', silent: 'nothing comes from the network, trying again', why: 'The connection may have been cut off. The log says more.', menu: 'Menu', fullscreen: 'Full screen', leave: 'Leave full screen', sound: 'Sound', keys: 'Keys',
    from: 'Start again from', log: 'Log', close: 'Close', hint: 'Move to the top edge for the menu', again: 'Start again',
    lose: 'What you did since the page opened is lost.', ended: 'The program has ended', failed: 'It did not start', retry: 'Try again',
    keyboard: 'This program needs a keyboard and a mouse.', rate: n => `${n} frames/s`, type: 'Input method', types: {auto: 'Automatic', on: 'On', off: 'Off'},
  },
  zh: {
    play: '开始', full: '全屏开始', window: '在窗口里开始', soon: '马上就好…', wait: '准备好后自动进入',
    loading: '正在载入', left: s => `大约还要 ${s} 秒`, almost: '就快好了', ready: '已就绪',
    now: '直接进入', slow: '比平时慢一些', got: (have, all) => `已下载 ${have} / ${all} MB`, minutes: m => `大约还要 ${m} 分钟`,
    still: '画面会随下载继续', silent: '网络暂时没有响应，正在重试', why: '可能是网络中断了，日志里有具体原因。', menu: '菜单', fullscreen: '全屏', leave: '退出全屏', sound: '声音', keys: '操作',
    from: '重新开始', log: '运行日志', close: '关闭', hint: '鼠标移到顶部边缘，可以打开菜单', again: '重新开始',
    lose: '会回到起点，这次打开后的进度不保留。', ended: '程序已经退出', failed: '没能启动', retry: '再试一次',
    keyboard: '需要键盘和鼠标，请在电脑上打开。', rate: n => `${n} 帧/秒`, type: '输入法', types: {auto: '自动', on: '打开', off: '关闭'},
  },
};

const ICONS = {
  menu: '<path d="M4 7h16M4 12h16M4 17h16"/>',
  full: '<path d="M9 4H4v5M15 4h5v5M9 20H4v-5M15 20h5v-5"/>',
  sound: '<path d="M4 9.5v5h3.5L12 19V5L7.5 9.5z"/><path d="M15.5 9a4 4 0 0 1 0 6M18 6.5a8 8 0 0 1 0 11"/>',
  type: '<path d="M3.5 7h17v10h-17zM7 10.5h.01M10.3 10.5h.01M13.7 10.5h.01M17 10.5h.01M8 14h8"/>',
  log: '<path d="M5 6l5 5-5 5M12 18h7"/>',
  close: '<path d="M6 6l12 12M18 6L6 18"/>',
};
const icon = name => {
  const holder = document.createElement('span');
  holder.className = 'icon';
  holder.innerHTML = `<svg viewBox="0 0 24 24" aria-hidden="true">${ICONS[name]}</svg>`;
  return holder;
};
const make = (name, props = {}, ...children) => {
  const element = Object.assign(document.createElement(name), props);
  element.append(...children);
  return element;
};
const stored = (key, otherwise) => {
  try {
    return JSON.parse(localStorage.getItem(key)) ?? otherwise;
  } catch {
    return otherwise;
  }
};
const store = (key, value) => {
  try {
    localStorage.setItem(key, JSON.stringify(value));
  } catch {}
};

// The way in that the page's address asks for, and the address's query with the start's under it: what
// the address says itself goes first.
export function startOf(app, search) {
  const own = new URLSearchParams(search);
  const start = app.starts?.find(one => one.id === own.get('start')) ?? app.starts?.[0] ?? {};
  const query = new URLSearchParams(start.query ?? '');
  for (const [key, value] of own) query.set(key, value);
  return {start, query};
}

// With no block of the snapshot for so long, the cover says so. On a slow line several come at once, one
// MiB each.
const SILENT_SECONDS = 40, GIVEN_UP_SECONDS = 400;

export class AppView {
  #app;
  #start;
  #words;
  #audio;
  #screen;
  #log;
  #cover;
  #menu;
  #wanted = false; // the person asked to go in
  #inside = false;
  #stopped = false; // ended or failed: nothing to go into
  #began = performance.now();
  #took; // how long the last visit's start took, in seconds
  #shown = 0; // frames so far
  #rate = 0;
  #told = 0; // when frames() was called last: not while the worker sleeps
  #steady = 0; // seconds on end at the rate the app wants
  #clock;
  onInputMethod = null; // (method): the person chose 'auto', 'on' or 'off' in the menu
  #hide = 0;
  #line = make('p', {id: 'appComing', role: 'status', hidden: true});
  #coming = null; // the snapshot, as far as it is there: {blocks, since, had, at: when a block came last}
  #expected; // the start goes on from a snapshot, of which nothing is known yet
  #arrived = 0; // when all of it was there, in seconds
  #silent = false; // a request was made again, and nothing came since

  constructor(app, start, {audio, screen, log}) {
    this.#app = app, this.#start = start, this.#audio = audio, this.#screen = screen, this.#log = log;
    this.#words = WORDS[(app.lang ?? navigator.language).slice(0, 2)] ?? WORDS.en;
    this.#expected = new URLSearchParams(start.query ?? '').has('restore');
    this.#took = stored(this.#key('took'), app.warm?.seconds ?? 5);
    document.documentElement.lang = app.lang ?? 'en';
    document.title = app.name;
    document.body.classList.add('app');
    if (audio) audio.volume = stored('vmia.volume', 1);
    this.#makeCover();
    this.#makeMenu();
    this.#clock = setInterval(() => {
      if (this.#inside) this.#beside();
      else this.#say();
    }, 500);
    // A key of the program's may be the browser's for closing the tab (Ctrl+W).
    addEventListener('beforeunload', event => { if (this.#inside && !this.#stopped) event.preventDefault(); });
    document.addEventListener('fullscreenchange', () => {
      this.#menu.full.lastChild.textContent = this.#words[document.fullscreenElement ? 'leave' : 'fullscreen'];
      // In full screen the browser's own keys can be the program's (Chromium); a long Esc leaves.
      if (document.fullscreenElement) navigator.keyboard?.lock?.().catch(() => {});
      else navigator.keyboard?.unlock?.();
    });
  }

  // ---- What page.mjs tells ------------------------------------------------------------------------

  // Once a second: the frames the program has shown since it began.
  frames(total) {
    const now = performance.now(), passed = now - this.#told; // more than a second where the worker slept
    this.#rate = Math.round((total - this.#shown) * 1000 / Math.max(passed, 1000));
    this.#told = now;
    this.#shown = total;
    if (total && !this.#stopped) this.#cover.root.classList.add('live');
    const {rate = 0} = this.#app.warm ?? {};
    this.#steady = total && this.#rate >= rate && passed < 2000 ? this.#steady + 1 : 0;
    this.#menu.rate.textContent = this.#words.rate(this.#rate);
    if (this.#ready && this.#wanted && !this.#inside) this.#enter();
    this.#say();
  }

  // The cache (blocks.mjs, RangeBlocks) that the snapshot the program goes on from comes to, all of it;
  // null: it comes only as it is used.
  coming(blocks) {
    this.#expected = false;
    this.#coming = blocks && {blocks, since: this.#elapsed, had: 0, at: this.#elapsed};
    this.#silent = false;
  }

  // A request failed for the moment and is made again; or the start goes on.
  waiting(yes) {
    this.#silent = yes;
    this.#say();
  }

  ended() { this.#stop(this.#words.ended, '', this.#words.again); }
  failed(text = this.#words.why) { this.#stop(this.#words.failed, text, this.#words.retry); }

  // ---- The cover ----------------------------------------------------------------------------------

  #key(what) { return `vmia.app.${this.#start.id ?? ''}.${what}`; }

  get #ready() {
    if (this.#stopped || !this.#shown) return false;
    const {warm} = this.#app;
    return !warm || this.#readyAt || this.#steady >= 2 || (!this.#coming && this.#elapsed - this.#arrived > (warm.most ?? 60));
  }
  #readyAt = 0;
  get #elapsed() { return (performance.now() - this.#began) / 1000; }

  #makeCover() {
    const app = this.#app, words = this.#words, start = this.#start;
    const go = full => {
      if (full) document.documentElement.requestFullscreen?.({navigationUI: 'hide'}).catch(() => {});
      this.#wanted = true;
      this.#cover.root.classList.add('wanted');
      if (this.#ready) this.#enter();
      this.#say();
    };
    const poster = make('div', {className: 'poster'});
    if (start.poster) poster.style.backgroundImage = `url(${JSON.stringify(new URL(start.poster, location.href).href)})`;
    const canFill = Boolean(document.documentElement.requestFullscreen);
    const play = make('button', {className: 'play', id: 'appPlay', textContent: canFill ? words.full : words.play});
    play.addEventListener('click', () => (this.#stopped ? location.reload() : go(canFill)));
    const windowed = make('button', {className: 'quiet', id: 'appWindow', textContent: words.window, hidden: !canFill});
    windowed.addEventListener('click', () => go(false));
    const now = make('button', {className: 'quiet', id: 'appNow', textContent: words.now, hidden: true});
    now.addEventListener('click', () => this.#enter());
    const log = make('button', {className: 'quiet', id: 'appLog', textContent: words.log, hidden: true});
    log.addEventListener('click', () => this.#showLog(true));
    const title = make('h1', {textContent: app.name}), note = make('p', {className: 'note', textContent: app.note ?? ''});
    const text = make('span', {className: 'text'}), fact = make('span', {className: 'fact'}), bar = make('i');
    const ways = make('nav', {className: 'ways'});
    if (app.starts?.length > 1) for (const one of app.starts) ways.append(this.#way(one));
    const keys = this.#keys();
    const keyboard = matchMedia('(any-pointer: fine)').matches ? '' : make('p', {className: 'warning', textContent: words.keyboard});
    const root = make('section', {id: 'cover'}, poster,
      make('div', {className: 'inner'},
        make('div', {className: 'main'}, title, note, ways,
          make('p', {className: 'about', textContent: start.note ?? ''}), keyboard,
          make('div', {className: 'actions'}, play, windowed, now, log)),
        keys ?? ''),
      make('div', {className: 'progress', role: 'status'}, make('div', {className: 'line'}, text, fact), make('div', {className: 'bar'}, bar)));
    document.body.append(this.#line);
    this.#cover = {root, title, note, play, windowed, now, log, text, fact, bar};
    document.body.append(root);
    this.#say();
  }

  // A way in: a link, so that it opens where any link does.
  #way(one) {
    const url = new URL(location.pathname, location.href);
    if (one !== this.#app.starts[0]) url.searchParams.set('start', one.id);
    const link = make('a', {href: url.href, textContent: one.name});
    if (one.id === this.#start.id) link.setAttribute('aria-current', 'page');
    return link;
  }

  #keys() {
    if (!this.#app.keys?.length) return null;
    return make('dl', {className: 'keys'}, ...this.#app.keys.map(({keys, does}) =>
      make('div', {}, make('dt', {}, ...keys.map(key => make('kbd', {textContent: key}))), make('dd', {textContent: does}))));
  }

  // How much of the snapshot is there, from 0 to 1, and how many seconds the rest takes at the speed so far.
  #progress() {
    const {blocks, since, had, at} = this.#coming, now = this.#elapsed;
    const have = Math.min(blocks.size * blocks.blockSize, blocks.sourceSize);
    if (have !== had) [this.#coming.had, this.#coming.at] = [have, now];
    else if (now - at > SILENT_SECONDS || !navigator.onLine) this.#silent = true;
    if (have !== had) this.#silent = false;
    // Nobody asks for the rest any more, after so long (read_ahead.mjs): it comes as it is used.
    if (have === blocks.sourceSize || now - this.#coming.at > GIVEN_UP_SECONDS) [this.#coming, this.#arrived] = [null, now];
    return {have, all: blocks.sourceSize, left: have ? (blocks.sourceSize - have) / have * (now - since) : Infinity};
  }

  #say() {
    if (this.#inside || this.#stopped) return;
    const {root, play, windowed, now, text, fact, bar} = this.#cover, words = this.#words;
    if (this.#ready && !this.#readyAt) {
      this.#readyAt = this.#elapsed;
      // Without what a slow line took, which says nothing of the next one.
      store(this.#key('took'), Math.round(Math.min(this.#readyAt, this.#app.warm?.most ?? 60)));
    }
    const got = this.#coming && this.#progress(), share = got ? got.have / got.all : 1;
    const left = Math.round(Math.max(this.#took - this.#elapsed, got ? got.left : 0));
    const time = left > 90 ? (left < Infinity ? words.minutes(Math.round(left / 60)) : '') : left > 2 ? words.left(left) : left > -10 ? words.almost : words.slow;
    text.textContent = this.#readyAt ? words.ready : this.#wanted ? words.wait : words.loading;
    fact.textContent = this.#readyAt ? '' : [share < 1 && words.got(...this.#megabytes(got)), this.#silent ? words.silent : time].filter(Boolean).join(' · ');
    // As far as the last visit's time says, and no further than the snapshot is there; slower towards the
    // end, and never full before it is ready.
    const far = Math.min(0.96 * (1 - Math.exp(-2 * this.#elapsed / this.#took)), 0.3 + 0.66 * (this.#expected ? 0 : share));
    bar.style.transform = `scaleX(${this.#readyAt ? 1 : far})`;
    root.classList.toggle('ready', Boolean(this.#readyAt));
    if (!this.#wanted) return;
    play.textContent = words.soon;
    play.disabled = true;
    windowed.hidden = true;
    now.hidden = !this.#shown;
  }

  #enter() {
    if (this.#inside || this.#stopped) return;
    this.#say();
    this.#inside = true;
    this.#cover.root.classList.add('gone');
    setTimeout(() => { if (this.#inside) this.#cover.root.hidden = true; }, 500);
    this.#menu.open.hidden = false;
    this.#screen.focus();
    this.#peek(5000);
    const hint = make('p', {id: 'appHint', textContent: this.#words.hint});
    document.body.append(hint);
    setTimeout(() => hint.remove(), 5000);
  }

  // Inside while the snapshot still comes: a picture that stands still waits for it, and a line says so.
  #beside() {
    const got = this.#coming && this.#progress(), words = this.#words;
    const still = this.#coming && (!this.#rate || performance.now() - this.#told > 2000);
    this.#line.hidden = !still;
    if (still) this.#line.textContent = `${words.got(...this.#megabytes(got))} · ${this.#silent ? words.silent : words.still}`;
    if (!this.#coming) clearInterval(this.#clock);
  }

  #megabytes({have, all}) { return [have, all].map(bytes => Math.round(bytes / 1e6)); }

  #stop(title, note, action) {
    if (this.#stopped) return;
    this.#line.hidden = true;
    this.#stopped = true;
    this.#inside = false;
    clearInterval(this.#clock);
    const {root, play, windowed, now, ...cover} = this.#cover;
    cover.title.textContent = title;
    cover.note.textContent = note;
    play.textContent = action;
    play.disabled = false;
    windowed.hidden = now.hidden = true;
    cover.log.hidden = false;
    this.#menu.open.hidden = true;
    this.#toggle(false);
    root.hidden = false;
    root.classList.remove('gone', 'live');
    root.classList.add('stopped');
    play.focus();
  }

  // The input method the person chose, or the site for this program.
  get inputMethod() { return stored('vmia.inputMethod', this.#app.inputMethod ?? 'auto'); }

  // ---- The menu -----------------------------------------------------------------------------------

  #makeMenu() {
    const words = this.#words;
    const row = (name, label, act) => {
      const button = make('button', {className: 'row'}, icon(name), make('span', {textContent: label}));
      button.addEventListener('click', act);
      return button;
    };
    const full = row('full', words.fullscreen, () => {
      if (document.fullscreenElement) document.exitFullscreen();
      else document.documentElement.requestFullscreen({navigationUI: 'hide'}).catch(() => {});
      this.#toggle(false);
    });
    full.hidden = !document.documentElement.requestFullscreen;
    const volume = make('input', {type: 'range', id: 'appVolume', min: 0, max: 100, value: Math.round((this.#audio?.volume ?? 0) * 100)});
    volume.setAttribute('aria-label', words.sound);
    volume.addEventListener('input', () => {
      this.#audio.volume = volume.value / 100;
      store('vmia.volume', this.#audio.volume);
    });
    // For a program that draws its text itself and tells nobody where its caret is (input.mjs, 'auto').
    const type = make('select', {id: 'appType'}, ...Object.entries(words.types).map(([value, textContent]) => make('option', {value, textContent})));
    type.value = this.inputMethod;
    type.addEventListener('change', () => {
      store('vmia.inputMethod', type.value);
      this.onInputMethod?.(type.value);
      this.#toggle(false); // chosen to type now
    });
    const log = row('log', words.log, () => {
      this.#toggle(false);
      this.#showLog(true);
    });
    const rate = make('span', {className: 'rate'});
    const again = make('div', {className: 'again'}, make('h2', {textContent: words.from}),
      make('p', {textContent: words.lose}), make('nav', {className: 'ways'}, ...(this.#app.starts ?? []).map(one => this.#again(one))));
    const keys = this.#keys();
    const panel = make('div', {id: 'appMenu', hidden: true},
      make('header', {}, make('b', {textContent: this.#app.name}), rate), full,
      this.#audio ? make('label', {className: 'row'}, icon('sound'), make('span', {textContent: words.sound}), volume) : '',
      make('label', {className: 'row'}, icon('type'), make('span', {textContent: words.type}), type),
      keys ? make('div', {}, make('h2', {textContent: words.keys}), keys) : '', this.#app.starts?.length ? again : '', log);
    const open = make('button', {id: 'appMenuButton', title: words.menu, hidden: true}, icon('menu'));
    open.setAttribute('aria-label', words.menu);
    open.setAttribute('aria-expanded', 'false');
    open.setAttribute('aria-controls', 'appMenu');
    open.addEventListener('click', () => this.#toggle(panel.hidden));
    const close = make('button', {id: 'appLogClose'}, icon('close'));
    close.setAttribute('aria-label', words.close);
    close.addEventListener('click', () => this.#showLog(false));
    this.#log.element.append(close);
    this.#menu = {panel, open, full, rate};
    document.body.append(open, panel);
    addEventListener('pointermove', event => { if (event.clientY < 56) this.#peek(2000); }, {passive: true, capture: true});
    addEventListener('pointerdown', event => {
      if (!panel.hidden && !panel.contains(event.target) && !open.contains(event.target)) this.#toggle(false);
    }, {capture: true});
    addEventListener('keydown', event => {
      if (event.code !== 'Escape' || (panel.hidden && this.#log.element.hidden)) return;
      event.stopPropagation();
      event.preventDefault();
      this.#toggle(false);
      this.#showLog(false);
    }, {capture: true});
  }

  // The same way in again is the page again: a link to where the page is would do nothing.
  #again(one) {
    const link = this.#way(one);
    link.addEventListener('click', event => {
      if (event.ctrlKey || event.metaKey || event.shiftKey) return;
      event.preventDefault();
      this.#stopped = true; // asked for: the browser need not ask again
      if (link.href === location.href) location.reload();
      else location.assign(link.href);
    });
    return link;
  }

  // The menu's button, for a while.
  #peek(ms) {
    if (!this.#inside) return;
    this.#menu.open.classList.add('near');
    clearTimeout(this.#hide);
    this.#hide = setTimeout(() => { if (this.#menu.panel.hidden) this.#menu.open.classList.remove('near'); }, ms);
  }

  #toggle(open) {
    const {panel, open: button} = this.#menu;
    if (panel.hidden === !open) return;
    panel.hidden = !open;
    button.setAttribute('aria-expanded', String(open));
    if (open) return button.classList.add('near');
    this.#peek(800);
    if (this.#inside) this.#screen.focus();
  }

  #showLog(open) {
    if (this.#log.element.hidden === !open) return;
    this.#log.element.hidden = !open;
    if (open) this.#log.shown();
    else if (this.#inside) this.#screen.focus();
  }
}
