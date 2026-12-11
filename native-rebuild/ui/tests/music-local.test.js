import test from "node:test";
import assert from "node:assert/strict";
import {createBridge} from "../bridge.js";
import {initialMusicState, musicPage, sortedLocalTracks, localPlayOrder} from "../music.js";
import {mountMusicDrop} from "../music-drop.js";

test("music page exposes a local import control and isolated drop zone", () => {
  const html = musicPage(initialMusicState());
  assert.match(html, /data-music-action="import-local"/);
  assert.match(html, /data-music-file-input/);
  assert.match(html, /data-music-drop-zone="local"/);
  assert.match(html, /accept="audio\//);
});

test("local tracks remain playable in the signed-out view", () => {
  const state = {
    ...initialMusicState(),
    queue: [{id: "local-1", title: "本地歌曲", source: "C:/Music/song.mp3", duration: 30}],
    current: {id: "local-1", title: "本地歌曲", source: "C:/Music/song.mp3", duration: 30},
  };
  const html = musicPage(state, {view: {nav: "local"}});
  assert.match(html, /本地歌曲/);
  assert.doesNotMatch(html, /登录，开启你的音乐/);
  const play = html.match(/<button\b[^>]*data-music-action="local-play"[^>]*aria-label="播放 本地歌曲"[^>]*>/)?.[0];
  assert.ok(play, "signed-out local navigation exposes the track's play control");
  assert.doesNotMatch(play, /\bdisabled\b/);

  const home = musicPage(state, {view: {nav: "recommendations"}});
  assert.match(home, /登录，开启你的音乐/);
  assert.match(home, /class="MusicProviderButtons"/);
  for (const provider of ["netease", "qq", "kugou"]) {
    assert.match(home, new RegExp(`<button\\b[^>]*data-music-provider-open="${provider}"[^>]*>`));
  }
});

test("local sorting covers the whole library before paging", () => {
  const tracks=Array.from({length:121},(_,index)=>({
    id:`local-${index}`,title:`歌曲 ${String(120-index).padStart(3,'0')}`,
    artist:`歌手 ${String(index%7).padStart(2,'0')}`,album:'',source:'',artwork:'',
    duration:121-index,available:true,error:'',
  }));
  const library={signedIn:false,localTracks:tracks,localTotal:tracks.length,localLimit:4096,
    localOffset:0,localLoading:false,localError:'',localMore:false};
  const first=musicPage(initialMusicState(),{view:{nav:'local',localSort:'title',localPage:0},library});
  const second=musicPage(initialMusicState(),{view:{nav:'local',localSort:'title',localPage:1},library});
  assert.match(first,/歌曲 000/);
  assert.doesNotMatch(first,/歌曲 120/);
  assert.match(second,/歌曲 120/);
  assert.match(second,/第 2 \/ 2 页 · 共 121 首/);
  assert.equal(sortedLocalTracks(tracks,{localSort:'duration',localDesc:true})[0].duration,121);
  const custom=tracks.map(track=>track.id).reverse();
  assert.deepEqual(sortedLocalTracks(tracks,{localSort:'custom',localOrder:custom}).map(track=>track.id),custom);
});

test("local page is clamped when filtered results become shorter", () => {
  const tracks=Array.from({length:121},(_,index)=>({id:`local-${index}`,title:index?'普通歌曲':'唯一匹配',
    artist:'歌手',album:'',source:'',artwork:'',duration:index,available:true,error:''}));
  const html=musicPage(initialMusicState(),{view:{nav:'local',localSort:'title',localPage:9,listQuery:'唯一'},
    library:{signedIn:false,localTracks:tracks,localTotal:1,localLimit:4096,localOffset:0,
      localLoading:false,localError:'',localMore:false}});
  assert.match(html,/唯一匹配/);
  assert.match(html,/第 1 \/ 1 页 · 共 1 首/);
});

test("local music files use WebView additional objects and the music dropzone command", () => {
  const messages = [];
  const files = [new File(["one"], "one.mp3"), new File(["two"], "two.flac")];
  const bridge = createBridge({
    postMessage: message => messages.push(message),
    postMessageWithAdditionalObjects: (...args) => messages.push(args),
  });
  assert.equal(bridge.musicDropFiles(files), true);
  assert.deepEqual(messages[0], ["v1|music|dropFiles", files]);
  assert.equal(bridge.send("window", "dropzone-music"), true);
  assert.deepEqual(messages[1], "v1|window|dropzone-music");
  assert.equal(bridge.musicDropFiles(Array.from({length: 33}, () => files[0])), false);
});

test("music drop only accepts files inside the enabled local zone", () => {
  const handlers = new Map(), received = [], errors = [];
  let enabled = true, active = false;
  const zone = {classList: {toggle: (_, value) => { active = value; }}};
  const root = {
    addEventListener: (name, handler) => handlers.set(name, handler),
    removeEventListener: name => handlers.delete(name),
  };
  const unmount = mountMusicDrop(root, {
    isEnabled: () => enabled,
    onFiles: files => received.push(files),
    onError: error => errors.push(error),
  });
  const files = [new File(["one"], "one.mp3"), new File(["two"], "two.flac")];
  const event = (local = true, data = files) => ({
    target: {closest: () => local ? zone : null},
    relatedTarget: null,
    dataTransfer: {types: ["Files"], files: data},
    prevented: false,
    preventDefault() { this.prevented = true; },
  });
  const drag = event();
  handlers.get("dragover")(drag);
  assert.equal(drag.prevented, true);
  assert.equal(drag.dataTransfer.dropEffect, "copy");
  assert.equal(active, true);
  const drop = event();
  handlers.get("drop")(drop);
  assert.equal(drop.prevented, true);
  assert.deepEqual(received, [files]);
  enabled = false;
  handlers.get("drop")(event());
  assert.equal(received.length, 1);
  enabled = true;
  handlers.get("drop")(event(true, Array.from({length: 33}, () => files[0])));
  assert.match(errors.at(-1), /32/);
  unmount();
  assert.equal(handlers.size, 0);
});

test("playing from the local list queues songs in the list's displayed order", () => {
  const tracks=['Charlie','alpha','Bravo','delta'].map((title,index)=>({id:`local-${index+1}`,title,artist:'',album:'',
    duration:10+index,available:index!==3,error:''}));
  const library={signedIn:false,localTracks:tracks};
  const titles=order=>order.map(id=>tracks.find(track=>track.id===id).title);
  // Default title sort, unavailable songs left out, selected song included.
  assert.deepEqual(titles(localPlayOrder(library,{nav:'local',localSort:'title'},'local-3')),['alpha','Bravo','Charlie']);
  assert.deepEqual(titles(localPlayOrder(library,{nav:'local',localSort:'title',localDesc:true},'local-3')),['Charlie','Bravo','alpha']);
  assert.deepEqual(titles(localPlayOrder(library,{nav:'local',localSort:'duration'},'local-1')),['Charlie','alpha','Bravo']);
  // A list filter narrows the queue to what is shown.
  assert.deepEqual(titles(localPlayOrder(library,{nav:'local',localSort:'title',listQuery:'a'},'local-2')),['alpha','Bravo','Charlie']);
  assert.deepEqual(titles(localPlayOrder(library,{nav:'local',localSort:'title',listQuery:'br'},'local-3')),['Bravo']);
  // Outside the local list, or for a song not in it, the native library order is kept.
  assert.deepEqual(localPlayOrder(library,{nav:'favorites'},'local-1'),[]);
  assert.deepEqual(localPlayOrder(library,{nav:'local',search:'x'},'local-1'),[]);
  assert.deepEqual(localPlayOrder(library,{nav:'local'},'local-9'),[]);
  // A large list is cut to a 512-song window that contains the selected song.
  const many=Array.from({length:800},(_,index)=>({id:`local-${index+1}`,title:`Song ${String(index).padStart(3,'0')}`,available:true}));
  const window=localPlayOrder({localTracks:many},{nav:'local',localSort:'title'},'local-700');
  assert.equal(window.length,512);
  assert.ok(window.includes('local-700'));
  assert.equal(window.at(-1),'local-800');
});

test("the library bridge accepts a bounded play order that contains the song", async () => {
  const {validMusicLibraryCommand,createMusicLibrary}=await import("../music-library.js");
  assert.ok(validMusicLibraryCommand('play',{id:'local-2',order:'local-1,local-2'}));
  assert.ok(validMusicLibraryCommand('play',{id:'local-2'}));
  assert.ok(!validMusicLibraryCommand('play',{id:'local-2',order:'local-1,local-3'}));
  assert.ok(!validMusicLibraryCommand('play',{id:'local-2',order:'local-2,local-2'}));
  assert.ok(!validMusicLibraryCommand('play',{id:'local-2',order:'local-2,C:/x.mp3'}));
  assert.ok(!validMusicLibraryCommand('enqueue',{id:'local-2',order:'local-2'}));
  const many=Array.from({length:513},(_,index)=>`local-${index+1}`).join(',');
  assert.ok(!validMusicLibraryCommand('play',{id:'local-1',order:many}));
  const sent=[];
  const library=createMusicLibrary({send:(action,fields)=>{sent.push({action,fields});return true;}});
  assert.ok(library.play('local-2',['local-1','local-2']));
  assert.ok(library.play('local-3'));
  assert.deepEqual(sent,[{action:'play',fields:{id:'local-2',order:'local-1,local-2'}},{action:'play',fields:{id:'local-3'}}]);
});
