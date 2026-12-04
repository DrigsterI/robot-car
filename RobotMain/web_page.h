// The control page served at "/" by RobotMain.
// Talks to the car through /forward, /backward, /left, /right, /stop,
// (each with ?sid=&seq=) and polls /status. Served by E1 only.
// static const: stays in flash instead of being copied onto the stack.
#pragma once

static const char WEB_PAGE[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Robot car</title>
  <style>
    * { box-sizing: border-box; }
    body {
      margin: 0;
      min-height: 100vh;
      display: grid;
      place-items: center;
      background: #0f172a;
      color: #e2e8f0;
      font-family: Arial, sans-serif;
    }
    main {
      width: min(92vw, 410px);
      padding: 24px;
      text-align: center;
      background: #1e293b;
      border-radius: 20px;
      box-shadow: 0 18px 45px #020617;
    }
    h1 { margin: 0 0 6px; font-size: 28px; }
    .sub { margin: 0 0 20px; color: #94a3b8; }
    .pad {
      display: grid;
      grid-template-columns: repeat(3, 1fr);
      gap: 12px;
    }
    .move, #stop {
      min-height: 84px;
      border: 0;
      border-radius: 16px;
      color: white;
      font-size: 31px;
      font-weight: bold;
      cursor: pointer;
      touch-action: none;
    }
    .move { background: #2563eb; box-shadow: 0 4px #1d4ed8; }
    #stop { background: #dc2626; font-size: 17px; box-shadow: 0 4px #991b1b; }
    .move:active, #stop:active { transform: translateY(3px); box-shadow: 0 1px currentColor; }
    .empty { visibility: hidden; }
    .key { margin-left: 5px; font-size: 12px; color: #bfdbfe; }
    .help { margin: 20px 0 0; font-size: 14px; color: #cbd5e1; }
    .status { display: flex; flex-wrap: wrap; gap: 6px; justify-content: center; margin: 0 0 18px; }
    .pill { padding: 5px 10px; border-radius: 999px; background: #334155; color: #cbd5e1; font-size: 13px; }
    .pill.ok { background: #14532d; color: #bbf7d0; }
    .pill.bad { background: #7f1d1d; color: #fecaca; }
    .pill.on { background: #166534; color: #dcfce7; }
    .pill.warn { background: #78350f; color: #fde68a; }
    body.offline .pad, body.standby .pad { opacity: 0.4; }
  </style>
</head>
<body>
  <main>
    <h1>Robot car</h1>
    <p class="sub">Hold button to move</p>
    <div class="status" aria-live="polite">
      <span id="st-conn" class="pill">Connecting&hellip;</span>
      <span id="st-control" class="pill">Control: &ndash;</span>
      <span id="st-motors" class="pill">Motors: &ndash;</span>
      <span id="st-gamepad" class="pill">Gamepad: &ndash;</span>
      <span id="st-driver" class="pill">Driver: &ndash;</span>
      <span id="st-peer" class="pill">E2: &ndash;</span>
      <span id="st-battery" class="pill">Battery: &ndash;</span>
    </div>
    <div class="pad">
      <div class="empty"></div>
      <button class="move" data-command="forward" aria-label="Forward">&uarr;<span class="key">W</span></button>
      <div class="empty"></div>
      <button class="move" data-command="left" aria-label="Turn left">&larr;<span class="key">A</span></button>
      <button id="stop" type="button">STOP</button>
      <button class="move" data-command="right" aria-label="Turn right">&rarr;<span class="key">D</span></button>
      <div class="empty"></div>
      <button class="move" data-command="backward" aria-label="Backward">&darr;<span class="key">S</span></button>
      <div class="empty"></div>
    </div>
    <p class="help">Release button to stop. Space also stops.</p>
  </main>
  <script>
    let activeCommand = null;
    let repeatTimer = null;
    // sid + seq let the car ignore requests that arrive out of order.
    const sid = Math.random().toString(36).slice(2, 10);
    let seq = 0;
    const send = command =>
      fetch('/' + command + '?sid=' + sid + '&seq=' + (++seq), { cache: 'no-store' }).catch(() => {});

    function start(command) {
      if (activeCommand === command) return;
      activeCommand = command;
      clearInterval(repeatTimer);
      send(command);
      repeatTimer = setInterval(() => send(command), 150);
    }

    function stop() {
      activeCommand = null;
      clearInterval(repeatTimer);
      repeatTimer = null;
      send('stop');
    }

    document.querySelectorAll('[data-command]').forEach(button => {
      button.addEventListener('pointerdown', event => {
        event.preventDefault();
        if (button.setPointerCapture) button.setPointerCapture(event.pointerId);
        start(button.dataset.command);
      });
      button.addEventListener('pointerup', stop);
      button.addEventListener('pointercancel', stop);
      button.addEventListener('lostpointercapture', stop);
      button.addEventListener('contextmenu', event => event.preventDefault());
    });

    document.getElementById('stop').addEventListener('pointerdown', event => {
      event.preventDefault();
      stop();
    });


    const keys = { KeyW: 'forward', KeyA: 'left', KeyS: 'backward', KeyD: 'right' };
    // Movement keys held down, oldest first. The newest one drives; releasing
    // it falls back to the one still held instead of stopping.
    const heldKeys = [];
    window.addEventListener('keydown', event => {
      if (event.code === 'Space') {
        event.preventDefault();
        heldKeys.length = 0;
        stop();
        return;
      }
      const command = keys[event.code];
      if (!command) return;
      event.preventDefault();
      if (event.repeat) return;  // Auto-repeat: already driving.
      if (!heldKeys.includes(event.code)) heldKeys.push(event.code);
      start(command);
    });
    window.addEventListener('keyup', event => {
      const index = heldKeys.indexOf(event.code);
      if (index < 0) return;
      event.preventDefault();
      heldKeys.splice(index, 1);
      if (activeCommand !== keys[event.code]) return;  // Not the one driving.
      if (heldKeys.length > 0) start(keys[heldKeys[heldKeys.length - 1]]);
      else stop();
    });
    window.addEventListener('blur', () => {
      heldKeys.length = 0;
      stop();
    });

    // Status bar: poll /status; show "Disconnected" if no answer for 1.5 s.
    const el = id => document.getElementById(id);
    let lastStatusOkMs = 0;

    async function pollStatus() {
      const abort = new AbortController();
      const timer = setTimeout(() => abort.abort(), 1000);
      try {
        const response = await fetch('/status', { cache: 'no-store', signal: abort.signal });
        const s = await response.json();
        lastStatusOkMs = Date.now();
        el('st-control').textContent = 'Control: ' + s.control;
        el('st-motors').textContent = 'Motors: ' + s.motors;
        el('st-gamepad').textContent = 'Gamepad: ' + s.gamepad;
        // E1 serves this page; while E2 drives, web commands can't reach the motors.
        const e2Drives = s.driver === 'E2';
        el('st-driver').textContent = 'Driver: ' + s.driver + (e2Drives ? ' (web control off)' : '');
        el('st-driver').className = 'pill' + (e2Drives ? ' warn' : ' ok');
        el('st-peer').textContent = 'E2: ' + (s.peer === 'lost' ? 'not responding' : s.peer.replace(',', ', '));
        el('st-peer').className = 'pill' + (s.peer === 'lost' ? ' bad' : '');
        document.body.classList.toggle('standby', e2Drives);
        const battery = el('st-battery');
        battery.textContent = s.batteryState === 'none'
          ? 'Battery: none'
          : 'Battery: ' + s.battery.toFixed(2) + ' V' +
            (s.batteryState === 'ok' ? '' : ' (' + s.batteryState.toUpperCase() + ')');
        battery.className = 'pill' + ({ ok: ' ok', low: ' warn', empty: ' bad' }[s.batteryState] || '');
      } catch (error) {
        // Timed out or failed; the connection check below handles it.
      }
      clearTimeout(timer);
      setTimeout(pollStatus, 500);
    }

    function updateConnection() {
      const online = Date.now() - lastStatusOkMs < 1500;
      el('st-conn').textContent = online ? 'Connected' : 'Disconnected';
      el('st-conn').className = 'pill ' + (online ? 'ok' : 'bad');
      document.body.classList.toggle('offline', !online);
    }

    pollStatus();
    setInterval(updateConnection, 500);
  </script>
</body>
</html>
)HTML";
