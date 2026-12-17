const $ = (selector) => document.querySelector(selector);
const toggle = $("#toggle");
const closeNav = () => toggle.setAttribute("aria-expanded", "false");
toggle.onclick = () =>
  toggle.setAttribute("aria-expanded", toggle.getAttribute("aria-expanded") !== "true");
document.addEventListener("click", (event) => {
  if (event.target !== toggle) closeNav();
});
document.addEventListener("keydown", (event) => {
  if (event.key === "Escape" && toggle.getAttribute("aria-expanded") === "true") {
    closeNav();
    toggle.focus();
  }
});
$("header").addEventListener("focusout", (event) => {
  if (event.relatedTarget && !$("header").contains(event.relatedTarget)) closeNav();
});
const links = [...document.querySelectorAll("nav a")];
function updateNav() {
  let current;
  for (const link of links) {
    if (!link.hidden && $(link.hash).getBoundingClientRect().top <= 120) current = link;
  }
  if ($("#start").getBoundingClientRect().top <= 120) current = null;
  for (const link of links) {
    if (link === current) link.setAttribute("aria-current", "location");
    else link.removeAttribute("aria-current");
  }
}
window.addEventListener("scroll", updateNav, { passive: true });
updateNav();

const brightness = $(".slider input");
brightness.oninput = () => {
  $(".device").style.setProperty("--dim", (5 - brightness.value) * 0.17);
  brightness.setAttribute("aria-valuetext", brightness.value + " of 5");
};
brightness.oninput();

// Decorative wave on the video title panel.
for (let n = 0; n < 42; n++) {
  const line = document.createElementNS("http://www.w3.org/2000/svg", "path");
  line.setAttribute(
    "d",
    `M260 365 C590 ${360 - n * 6} 640 ${-185 + n * 13} 850 ${162 + n * 3} S1100 ${250 - n * 10} 1200 40`,
  );
  line.setAttribute("stroke", n % 3 ? "#52eaff" : "#b2fbff");
  line.setAttribute("fill", "none");
  line.setAttribute("opacity", 0.48);
  $(".wave").append(line);
}

const icons = {
  nand: "M4 6a8 3 0 1 0 16 0a8 3 0 1 0-16 0v12a8 3 0 0 0 16 0V6M4 12a8 3 0 0 0 16 0",

  menu: "M3 3h7v7H3zM14 3h7v7h-7zM3 14h7v7H3zM14 14h7v7h-7z",
  controls: "M2 5h20v14H2zM6 9h1m4 0h2m4 0h1M6 12h1m4 0h2m4 0h1M8 15h8",
  account: "M16 7a4 4 0 1 1-8 0 4 4 0 1 1 8 0M4 21v-1a8 6 0 0 1 16 0v1Z",
  chat: "M5 5h8q3 0 3 3v8q0 3-3 3H5q-3 0-3-3V8q0-3 3-3ZM16 10l6-4v12l-6-4",
  "real-gamepad": "M6 5h12q5 0 5 7t-5 7H6q-5 0-5-7t5-7ZM7 8h10v8H7zM4 10v1m16 2v1",
};
const shots = [
  ["menu", "Wii U Menu", "WaraWara Plaza above the GamePad screen with System Settings selected"],
  ["brightness", "GamePad Settings", "Brightness, power saving and rumble controls"],
  ["controls", "Custom controls", "Keyboard mappings in the Input window"],
  ["audio", "Audio", "Separate TV and GamePad volume sliders"],
  ["access", "Camera and microphone", "Independent camera and microphone permissions"],
  ["real-gamepad", "GamePad Connection", "Automatic USB Wi-Fi adapter selection"],
];
const gallery = [];
const viewer = $("dialog");
let index;
function showShot(next) {
  index = (next + gallery.length) % gallery.length;
  const { image, title } = gallery[index];
  $("dialog img").src = image.src;
  $("dialog img").alt = image.alt;
  $("dialog span").textContent = title + " · " + (index + 1) + " / " + gallery.length;
  if (!viewer.open) viewer.showModal();
}
for (const article of document.querySelectorAll("article")) {
  const id = article.id;
  article.insertAdjacentHTML(
    "afterbegin",
    `<svg aria-hidden="true" viewBox="0 0 24 24"><path d="${icons[id]}"/></svg>`,
  );
}
for (const [id, title, alt] of shots) {
  const image = new Image();
  image.alt = alt;
  image.loading = "lazy";
  image.src = "media/" + id + ".png";
  const button = document.createElement("button");
  button.append(image, title);
  const position = gallery.length;
  button.onclick = () => showShot(position);
  gallery.push({ image, title });
  $(".shots").append(button);
}
const [prev, next] = viewer.querySelectorAll("div button");
prev.hidden = next.hidden = gallery.length < 2;
prev.onclick = () => showShot(index - 1);
next.onclick = () => showShot(index + 1);
viewer.onkeydown = (event) => {
  if (event.key === "ArrowLeft") prev.click();
  if (event.key === "ArrowRight") next.click();
};
