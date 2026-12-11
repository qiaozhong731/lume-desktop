import { syncMusicDesktopControls } from "./pages.js";
import { mountMusicDrop } from "./music-drop.js";
import { initialMusicState, normalizeMusicState, applyMusicLyrics, applyMusicScore } from "./music-runtime-state.js";
import { t } from "./localization.js";

// Music domain: desktop media controls, the lazily loaded music runtime and
// music bridge messages. state stays with app.js: reads go through the
// injected getState() and music never writes the shared state; music view
// state (musicState/musicViewState/…) is domain-local, matching the original
// app.js module lets.
export function createAppMusic({ bridge, content, getState, showNotice, t,
  dispatch, titlebar, updateVisibility, notices, importMusicEntry }) {
  let musicState = initialMusicState(),
    musicLyricsRequestKey = "",
    musicNativeVisible = null,
    musicViewState = null,
    musicDesktopState = { enabled: false, pending: false },
    musicDesktopPromise = null,
    musicDesktopController = null,
    musicRuntime = null,
    musicRuntimePromise = null,
    musicOpenGeneration = 0;
  const unmountMusicDrop = mountMusicDrop(document, {
    isEnabled: () => getState().view === "music",
    onError: text => showNotice(text === "一次最多导入 32 个音乐文件"
      ? t("一次最多导入 32 个音乐文件", "You can import up to 32 music files at a time.") : text),
    onFiles: files => {
      if (bridge.musicDropFiles(files)) notices.dismiss();
      else showNotice(t("无法接收拖入的音乐文件，请使用导入本地音乐或更新 WebView2 Runtime", "Could not receive music files. Use Import local music or update WebView2 Runtime."));
    },
  });
  function exitMusicFullscreen() {
    if (!getState().fullscreen) return false;
    bridge.send('window', 'maximize');
    return true;
  }
  function syncMusicDesktopState(value) {
    musicDesktopState = { ...value, pending: false };
    syncMusicDesktopControls(content, musicDesktopState);
  }
  function ensureMusicDesktopController() {
    if (musicDesktopController) return Promise.resolve(musicDesktopController);
    if (!musicDesktopPromise) {
      musicDesktopPromise = import('./music-desktop.js').then(({ createMusicDesktop }) => {
        const controller = createMusicDesktop({
          send: (action, fields) => bridge.musicDesktop(action, fields),
          onChange: value => syncMusicDesktopState(value),
          // Availability prompts use the active UI language (原为硬编码中文).
          onError: error => showNotice(error === 'smtc'
            ? t('系统媒体控制暂不可用，应用内播放不受影响', 'System media controls are unavailable. In-app playback is unaffected.')
            : t('桌面音乐组件操作失败，请重试', 'The desktop music component operation failed. Please try again.')),
        });
        if (musicDesktopState.type === 'music-desktop-state') controller.receive(musicDesktopState);
        musicDesktopController = controller;
        return controller;
      });
    }
    return musicDesktopPromise;
  }
  // Music immersive mode tucks the window bar away like fullscreen does, only on the music page.
  let musicImmersive = false;
  function syncTitlebarImmersive() { titlebar.setImmersive(getState().view === "music" && musicImmersive); }
  function createRuntime(createMusicRuntime) {
    return createMusicRuntime({
      bridge, content, showNotice, translate: t,
      syncDesktopControls: syncMusicDesktopState, onExitFullscreen: exitMusicFullscreen,
      onImmersiveChange: value => { musicImmersive = value; syncTitlebarImmersive(); },
      initialDesktopState: musicDesktopState, initialViewState: musicViewState,
    });
  }
  function loadRuntime() {
    if (musicRuntime) return Promise.resolve(musicRuntime);
    if (!musicRuntimePromise) {
      musicRuntimePromise = importMusicEntry().then(({ createMusicRuntime }) => {
        const runtime = createRuntime(createMusicRuntime);
        runtime.setCloseAndNavigate(() => dispatch({ type: 'music-leave' }));
        return runtime;
      });
    }
    return musicRuntimePromise;
  }
  function openMusicDesktopSettings() {
    musicViewState = { ...musicViewState, screen: 'desktop' };
    musicRuntime?.setViewState(musicViewState);
    dispatch({ type: 'navigate', view: 'music' });
  }
  function openMusicPage() {
    if (musicRuntime) {
      musicRuntime.render(musicState);
      updateVisibility();
      return Promise.resolve(true);
    }
    const generation = ++musicOpenGeneration;
    return loadRuntime().then(runtime => {
      if (generation !== musicOpenGeneration || getState().view !== 'music') {
        runtime.dispose();
        return false;
      }
      musicRuntime = runtime;
      runtime.render(musicState);
      updateVisibility();
      return true;
    }).catch(error => {
      if (generation === musicOpenGeneration) showNotice(t('音乐模块加载失败，请重试', 'Could not load the music module. Please try again.'));
      return false;
    });
  }
  function closeMusicPage() {
    ++musicOpenGeneration;
    if (musicRuntime) {
      musicViewState = musicRuntime.close(musicState) || musicViewState;
      musicRuntime.dispose();
      musicRuntime = null;
    }
    musicRuntimePromise = null;
    musicState = { ...musicState, lyrics: [] };
    musicLyricsRequestKey = "";
    musicNativeVisible = null;
  }
  function requestMusicLyrics() {
    const track = musicState.current;
    if (!musicRuntime || getState().view !== "music" || !musicState.pageVisible || !getState().visible || document.hidden || !track) return;
    const key = `${musicState.session}:${track.id}:${track.source}`;
    if (key === musicLyricsRequestKey) return;
    if (bridge.music("loadLyrics", { session: musicState.session, id: track.id })) musicLyricsRequestKey = key;
  }
  // Pushes the runtime's own visibility into the native component. Named
  // separately from the injected updateVisibility: calling the app-level one
  // bare here passed undefined into this function and the library flipped
  // visible true/false forever (the music-page hang).
  function updateMusicRuntimeVisibility(visible) {
    musicRuntime?.setVisible(visible, musicState);
    if (musicRuntime && musicNativeVisible !== visible) {
      musicNativeVisible = visible;
      if (!visible) musicLyricsRequestKey = "";
      if (visible) requestMusicLyrics();
    }
  }

  // Titlebar music button: reset desktop-screen view state and navigate.
  function handleTitlebarMusic() {
    if (getState().view !== "music" && musicViewState?.screen === "desktop") musicViewState = { ...musicViewState, screen: "home" };
    dispatch(getState().view === "music" ? { type: "music-leave" } : { type: "navigate", view: "music" });
  }

  // dispatch branch for music host messages, in the original order:
  // music-desktop-state → runtime receive → music-state → resource-snapshot
  // → music-score → music-lyrics. true = consumed.
  function handleEvent(event) {
    if (event.type !== 'host') return false;
    if (event.message.type === 'music-desktop-state') {
      musicDesktopState = event.message;
      musicDesktopController?.receive(event.message);
      syncMusicDesktopControls(content, musicDesktopState);
      musicRuntime?.receive(event.message);
      return true;
    }
    if (musicRuntime?.receive(event.message)) return true;
    // The shell posts MV state on every music pass, unchanged or not, so a music
    // view that loads later still gets a frame. Only the music view uses it:
    // letting it fall through re-rendered the whole page on every tick, which ate
    // clicks and, on a wallpaper detail, restarted the preview, whose restart
    // posted MV state again (a loop that froze the page).
    if (event.message.type === "music-mv-state") return true;
    if (event.message.type === "music-state") {
      const previousKey = musicState.current ? `${musicState.session}:${musicState.current.id}:${musicState.current.source}` : "";
      musicState = normalizeMusicState(event.message, musicState);
      musicRuntime?.updateMusicState(musicState);
      if (previousKey !== `${musicState.session}:${musicState.current?.id || ""}:${musicState.current?.source || ""}`) musicLyricsRequestKey = "";
      requestMusicLyrics();
      return true;
    }
    if (event.message.type === "resource-snapshot") {
      return true;
    }
    if (event.message.type === "music-score") {
      if (musicRuntime) {
        musicState = applyMusicScore(musicState, event.message);
        musicRuntime.updateMusicState(musicState);
      }
      return true;
    }
    if (event.message.type === "music-lyrics") {
      if (musicRuntime) {
        musicState = applyMusicLyrics(musicState, event.message);
        musicRuntime.updateMusicState(musicState);
      }
      return true;
    }
    return false;
  }

  // Content click branch: clicks inside the music surface are owned by the
  // music runtime. true = consumed (original guard returned early).
  function isMusicRoot(button) {
    return !!button.closest("[data-music-root]");
  }
  function toggleDesktop() {
    ensureMusicDesktopController().then(controller => {
      controller.setEnabled(!musicDesktopState.enabled);
    });
  }
  // Keydown branch: Escape exits the native fullscreen on the music page.
  function handleKeydown(event) {
    if (getState().view === 'music' && event.key === 'Escape' && !event.defaultPrevented && !event.repeat &&
      !document.querySelector('dialog[open]') && exitMusicFullscreen()) {
      event.preventDefault();
      return true;
    }
    return false;
  }

  function dispose() {
    // Original beforeunload music lines, kept in their original order.
    unmountMusicDrop();
    closeMusicPage();
    musicDesktopController?.dispose();
  }

  return {
    desktopState: () => musicDesktopState,
    isMusicView: () => getState().view === "music",
    exitMusicFullscreen,
    openMusicDesktopSettings,
    openMusicPage,
    closeMusicPage,
    syncTitlebarImmersive,
    handleTitlebarMusic,
    handleEvent,
    isMusicRoot,
    toggleDesktop,
    handleKeydown,
    updateMusicRuntimeVisibility,
    dispose,
  };
}
