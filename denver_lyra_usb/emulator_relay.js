// Appended to the upstream emulator module by the localhost relay.
const denverHeaders = { 'X-Lyra-Bridge': '1' };
let denverFrame = null;
let denverBusy = false;
let denverLog = [];
const denverKeys = { 'volume-up': '+', 'volume-down': '-', back: 'b' };
const upstreamDrawFrame = drawFrame;
const upstreamAddConsole = addConsole;
drawFrame = function (buffer) {
  upstreamDrawFrame(buffer);
  if (buffer.byteLength === 307205 && canvas.width === 320 && canvas.height === 480) {
    denverFrame = buffer;
  }
};
addConsole = function (text) {
  upstreamAddConsole(text);
  denverLog.push(String(text).slice(0, 1024));
  if (denverLog.length > 50) denverLog.shift();
};

async function denverExchange() {
  if (denverBusy) return;
  denverBusy = true;
  try {
    const response = await fetch('/denver/touch', { headers: denverHeaders });
    if (response.ok) {
      for (const point of await response.json()) {
        if (running && !paused) {
          const input = point.button
            ? { t: 'key', src: 'uart0', data: denverKeys[point.button] }
            : { t: 'touch', x: point.x, y: point.y, down: point.down ? '1' : '0' };
          worker.postMessage({ op: 'text', data: JSON.stringify(input) });
        }
      }
    }
    if (denverFrame) {
      const latest = denverFrame;
      denverFrame = null;
      await fetch('/denver/frame', { method: 'POST', headers: denverHeaders, body: latest });
    }
    if (denverLog.length) {
      const lines = denverLog.splice(0);
      await fetch('/denver/log', { method: 'POST', headers: denverHeaders, body: JSON.stringify(lines) });
    }
  } catch (error) {
    // Avoid adding relay diagnostics to the log queue itself.
    console.warn('Denver relay:', error);
  } finally {
    denverBusy = false;
  }
}
setInterval(denverExchange, 40);
