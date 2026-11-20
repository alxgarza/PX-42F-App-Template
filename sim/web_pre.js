// The simulator in a web page (`make web`): put before the compiled sim.c
// (emcc --pre-js), so FS, IDBFS and the heap are in reach. The page
// (sim/web.html) gives window.pxPage (frame, sound, stop, ended) and fills
// window.pxQueue with the keys' lines ("down R0C1", "up R0C1").

// The drive: /drive, kept in the browser (IndexedDB) between visits.
Module.preRun = (Module.preRun || []).concat(() => {
  FS.mkdir('/drive');
  FS.mount(IDBFS, {}, '/drive');
  addRunDependency('drive');
  FS.syncfs(true, () => removeRunDependency('drive'));
});
// The files the app comes with (sim/drive and the tones, packed at /start):
// the ones the visitor's drive hasn't got yet, added; theirs are kept.
function pxAddMissing(from, to) {
  for (const name of FS.readdir(from)) {
    if (name === '.' || name === '..') continue;
    const a = from + '/' + name, b = to + '/' + name;
    if (FS.isDir(FS.stat(a).mode)) {
      if (!FS.analyzePath(b).exists) FS.mkdir(b);
      pxAddMissing(a, b);
    } else if (!FS.analyzePath(b).exists) FS.writeFile(b, FS.readFile(a));
  }
}
Module.onRuntimeInitialized = () => { // after the drive and /start are both in, before main()
  if (FS.analyzePath('/start').exists) pxAddMissing('/start', '/drive');
};
let pxSaving = false;
function pxSave() { // the drive back to the browser's store, now and then and when leaving
  if (pxSaving) return;
  pxSaving = true;
  FS.syncfs(false, () => { pxSaving = false; });
}
Module.postRun = (Module.postRun || []).concat(() => setInterval(pxSave, 2000));
addEventListener('pagehide', pxSave);

// sim.c's emit(): 'F' a frame, 'S' a sound's path on the drive, 'X' stop.
Module.pxEmit = (tag, ptr, len) => {
  const page = window.pxPage;
  if (tag === 70) page.frame(HEAPU8.slice(ptr, ptr + len));
  else if (tag === 83) {
    const path = UTF8ToString(ptr, len).trim();
    try { page.sound(FS.readFile('/drive' + path)); } catch (e) { /* not there: silence */ }
  } else if (tag === 88) page.stop();
};

// sim.c's live_input(): the next line, or -1.
Module.pxLine = (buf, size) => {
  const line = window.pxQueue.shift();
  if (line === undefined) return -1;
  stringToUTF8(line, buf, size);
  return line.length;
};

Module.onExit = () => { pxSave(); window.pxPage.ended(); };
