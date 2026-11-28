// Games viewer, wheel diagram and scroll reveals for the Jigglypuff site.

const GAMES = [
  {
    name: "Gaslight & Griffins", tag: "3D detective RPG",
    desc: "A gaslamp mystery across four towns, each built on an old myth. Gather clues, pin them together on a deduction board, break lies in interrogations and raise a team of partner creatures. There are 62 species, eleven original pieces of music and four endings.",
    shots: ["gaslight-fogmouth", "gaslight-title", "gaslight-sandmere", "gaslight-greenwold", "gaslight-skjold", "gaslight-wilds", "gaslight-team", "gaslight-boss"],
  },
  {
    name: "White Heron", tag: "3D flight",
    desc: "Fly the white heron over four lands, from dawn to night, gathering the wish lanterns people let go. Keep aloft through rings of wind and never touch water or land. Play the story, The Long Way Home, or the arcade worlds, which are made fresh every flight.",
    shots: ["white-heron-snow-lake", "white-heron-maple-hollow", "white-heron-river-citadel", "white-heron-white-cliffs", "white-heron-story-card", "white-heron-story-dawn", "white-heron-story-dusk", "white-heron-story-night", "white-heron-story-ending"],
  },
  {
    name: "Late for Tea", tag: "3D dash · 10 places",
    desc: "The White Rabbit's dash through Wonderland, from the pool of tears to the croquet ground, to reach the Mad Hatter's party by four. The storybook cards use John Tenniel's 1865 illustrations.",
    shots: ["late-for-tea-title", "late-for-tea-roses", "late-for-tea-pool", "late-for-tea-mushrooms", "late-for-tea-cheshire", "late-for-tea-kitchen", "late-for-tea-forest", "late-for-tea-chessboard", "late-for-tea-cricket", "late-for-tea-quadrille", "late-for-tea-tea-party"],
  },
  {
    name: "Lamplighter", tag: "Endless · gravity",
    desc: "Swing from world to world on their gravity and relight their lamps before the Hush puts the stars to sleep.",
    shots: ["lamplighter-rings", "lamplighter-title", "lamplighter-amber", "lamplighter-comets", "lamplighter-deep", "lamplighter-rose"],
  },
  {
    name: "Ariadne's Thread", tag: "Labyrinth · 10 levels",
    desc: "The myth of the Cretan labyrinth in ten levels, drawn like Greek vase paintings. A new labyrinth is generated every time you play.",
    shots: ["ariadne-maze", "ariadne-title", "ariadne-thread", "ariadne-loom", "ariadne-minotaur"],
  },
  {
    name: "Raise the Emerald City", tag: "Stacker · 6 lands",
    desc: "Drop the Wizard's swinging floors squarely on top of each other to rebuild Oz, across six lands. The storybook cards use W. W. Denslow's 1900 illustrations.",
    shots: ["emerald-city-spire", "emerald-city-title", "emerald-city-munchkin", "emerald-city-forest", "emerald-city-winkie", "emerald-city-perfect"],
  },
  {
    name: "Lullaby Run", tag: "Night racer · 11 districts",
    desc: "A racer through a city at night, across eleven districts, with a live synthesised engine sound.",
    shots: ["lullaby-run", "lullaby-run-title"],
  },
  {
    name: "Cypress Night", tag: "Garden chase",
    desc: "A writer gathers the pages of his manuscript in a Persian garden while owls hunt him among the cypresses.",
    shots: ["cypress-night", "cypress-night-title"],
  },
  {
    name: "Cat Nap", tag: "Puzzle",
    desc: "A small minesweeper, with cats. Lift the cushions without waking the cats asleep underneath.",
    shots: ["cat-nap", "cat-nap-title"],
  },
];

const src = (s) => `img/screen-${s}.webp`;

// ---- games viewer ----
const list = document.getElementById("game-list");
const img = document.getElementById("viewer-img");
const titleEl = document.getElementById("game-title");
const tagEl = document.getElementById("game-tag");
const descEl = document.getElementById("game-desc");
const dotsEl = document.getElementById("dots");
let game = 0, shot = 0, showToken = 0;

GAMES.forEach((g, i) => {
  const li = document.createElement("li");
  li.setAttribute("role", "option");
  li.tabIndex = 0;
  li.innerHTML = `<img src="${src(g.shots[0])}" alt="" loading="lazy"><div><b></b><span></span></div>`;
  li.querySelector("b").textContent = g.name;
  li.querySelector("span").textContent = g.tag;
  li.addEventListener("click", () => selectGame(i));
  li.addEventListener("keydown", (e) => { if (e.key === "Enter" || e.key === " ") { e.preventDefault(); selectGame(i); } });
  list.appendChild(li);
});

function show(n) {
  const g = GAMES[game];
  shot = (n + g.shots.length) % g.shots.length;
  img.classList.add("fading");
  const next = new Image();
  next.src = src(g.shots[shot]);
  const token = ++showToken;
  const swap = () => {
    if (token !== showToken) return; // a newer click won

    img.src = next.src;
    img.alt = `${g.name}: screen ${shot + 1} of ${g.shots.length}`;
    img.classList.remove("fading");
  };
  next.decode ? next.decode().then(swap, swap) : (next.onload = swap);
  [...dotsEl.children].forEach((d, i) => d.classList.toggle("on", i === shot));
}

function selectGame(i) {
  game = i;
  const g = GAMES[i];
  titleEl.textContent = g.name;
  tagEl.textContent = g.tag + ` · ${g.shots.length} screen${g.shots.length > 1 ? "s" : ""}`;
  descEl.textContent = g.desc;
  [...list.children].forEach((li, k) => li.setAttribute("aria-selected", k === i));
  dotsEl.innerHTML = "";
  g.shots.forEach((_, k) => {
    const b = document.createElement("button");
    b.setAttribute("aria-label", `Screen ${k + 1}`);
    b.addEventListener("click", () => show(k));
    dotsEl.appendChild(b);
  });
  show(0);
}

document.getElementById("prev").addEventListener("click", () => show(shot - 1));
document.getElementById("next").addEventListener("click", () => show(shot + 1));

// Mouse wheel over the screen flips through it, like the console's wheel.
let wheelLock = 0;
document.querySelector(".bezel").addEventListener("wheel", (e) => {
  e.preventDefault();
  const now = performance.now();
  if (now - wheelLock < 220) return;
  wheelLock = now;
  show(shot + (e.deltaY > 0 || e.deltaX > 0 ? 1 : -1));
}, { passive: false });

// Arrow keys while the games section is on screen.
const gamesSection = document.getElementById("games");
document.addEventListener("keydown", (e) => {
  const r = gamesSection.getBoundingClientRect();
  if (r.top > innerHeight * 0.6 || r.bottom < innerHeight * 0.4) return;
  if (e.target.closest("input, textarea")) return;
  if (e.key === "ArrowRight") { show(shot + 1); e.preventDefault(); }
  else if (e.key === "ArrowLeft") { show(shot - 1); e.preventDefault(); }
});

// Swipe on touch screens.
let tx = null;
const bezel = document.querySelector(".bezel");
bezel.addEventListener("touchstart", (e) => { tx = e.touches[0].clientX; }, { passive: true });
bezel.addEventListener("touchend", (e) => {
  if (tx === null) return;
  const dx = e.changedTouches[0].clientX - tx;
  if (Math.abs(dx) > 40) show(shot + (dx < 0 ? 1 : -1));
  tx = null;
});

selectGame(0);

// ---- wheel diagram: hover a control to light it up ----
const wheelParts = document.querySelectorAll(".wheel [data-part]");
document.querySelectorAll(".control-list li").forEach((li) => {
  const part = li.dataset.part;
  const targets = [...wheelParts].filter((p) => p.dataset.part === part || (part === "left" && p.dataset.part === "right"));
  li.addEventListener("mouseenter", () => targets.forEach((t) => t.classList.add("lit")));
  li.addEventListener("mouseleave", () => targets.forEach((t) => t.classList.remove("lit")));
});
wheelParts.forEach((p) => {
  const key = p.dataset.part === "right" ? "left" : p.dataset.part;
  const li = document.querySelector(`.control-list li[data-part="${key}"]`);
  p.addEventListener("mouseenter", () => { p.classList.add("lit"); li && li.classList.add("lit"); });
  p.addEventListener("mouseleave", () => { p.classList.remove("lit"); li && li.classList.remove("lit"); });
});

// ---- reveal sections as they scroll in ----
const io = new IntersectionObserver((entries) => {
  entries.forEach((en) => { if (en.isIntersecting) { en.target.classList.add("in"); io.unobserve(en.target); } });
}, { threshold: 0.12 });
document.querySelectorAll(".section-head, .music-row, .features, .arcade, .steps, .inside, .wiring, .build, .stats")
  .forEach((el) => { el.classList.add("reveal"); io.observe(el); });
