import test from "node:test";
import assert from "node:assert/strict";

// app-music.js mounts its drop handler on the global document at creation.
globalThis.document ??= { addEventListener() {}, removeEventListener() {} };
const { createAppMusic } = await import("../app-music.js");

function music() {
  return createAppMusic({
    bridge: { send: () => true, musicDropFiles: () => true },
    content: { querySelectorAll: () => [] },
    getState: () => ({ view: "wallpaperDetail", fullscreen: false }),
    showNotice() {}, t: (zh) => zh, dispatch() {}, titlebar: {}, updateVisibility() {},
    notices: { dismiss() {} }, importMusicEntry: () => new Promise(() => {}),
  });
}

test("MV state is consumed even before the music view loads", () => {
  // The shell posts it on every music pass. Unconsumed, it fell through to a full
  // page render on each tick: clicks were lost and the wallpaper preview restarted
  // in a loop that froze the page.
  const domain = music();
  assert.equal(domain.handleEvent({ type: "host", message: { type: "music-mv-state" } }), true);
  domain.dispose();
});

test("unrelated host messages still reach the page", () => {
  const domain = music();
  assert.equal(domain.handleEvent({ type: "host", message: { type: "wallpaper-state" } }), false);
  domain.dispose();
});
