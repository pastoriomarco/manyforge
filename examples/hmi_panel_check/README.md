# HMI panel compatibility check

A small, self-contained test that tells you whether an industrial HMI panel's embedded browser (for example the
HTML browser / web control object of Siemens WinCC Unified) can host a modern web page: which JavaScript and CSS
features it supports, whether it works over http and https (with a self-signed certificate), whether WebSocket
connections stay up for 30 minutes and survive network cuts and server restarts, how touch input behaves, how it
copes with a screen that updates 50 values at 10 Hz for an hour, and whether the page reloads on screen changes,
screensaver or panel restart.

It has no dependency on ManyForge. The server uses only the Python standard library; the page needs no internet.

## What you need

- A PC or Linux host on the same network as the panel (the Windows PC with TIA Portal is fine), with
  **Python 3.10 or newer**. No pip packages are needed for http.
- For the https part, a self-signed certificate is generated at the first start. That needs **one** of:
  `pip install cryptography` (works everywhere, recommended on Windows), or the `openssl` command on the PATH
  (Linux; Git for Windows also ships one). Without both, the server still runs but https is disabled and says so.
  You can also put your own `server.crt` and `server.key` into `certs/`.
- The host must let the panel reach it: on Windows allow inbound TCP **8080 and 8443** in the firewall, for example
  (administrator prompt):
  `netsh advfirewall firewall add rule name="hmi-check" dir=in action=allow protocol=TCP localport=8080,8443`
  and remove it afterwards with `netsh advfirewall firewall delete rule name="hmi-check"`.
- Both host and panel need fixed IP addresses on the same subnet (or a route). Note the host's IP: `<host>` below.

## Start the server

```
python server.py --host-ip 192.168.1.20
```

Run from this folder. Replace 192.168.1.20 with the host IPv4 address before first start (use `py` on Windows or `python3` on Linux).
The server reuses an existing certificate and key. If the IP changes, stop the server, move both files out of `certs/` and restart. Import the new certificate on the panel.
With HTTPS available it prints the two URLs, the path of `certs/server.crt` (to import on the panel) and
the certificate fingerprint. Leave it running for the whole test; Ctrl+C stops it cleanly. Options: `--http-port`,
`--https-port`, `--host-ip` (if the wrong address is detected, it goes into the certificate), `--values` and `--hz`
(defaults for direct `/values` connections only). For the page, use `?n=50&hz=10` to set the load.

On Linux with Docker instead (host networking, ports 8080 and 8443):

```
docker build -t hmi-panel-check .
docker run --rm --network host -v "$PWD/certs:/app/certs" -v "$PWD/results:/app/results" hmi-panel-check python server.py --host-ip 192.168.1.20
```

Results are written to `results/<panel-ip>-<date>.jsonl`; the total is bounded to 50 MiB. Move old results out before another run if space is low. A full store rejects new writes.
First check from a laptop browser that `http://<host>:8080/` shows the page.

## TIA Portal side (WinCC Unified), step by step

1. In the TIA Portal project open the Unified panel's **Screens**, add a new screen (for example `HtmlCheck`) and
   make it the start screen (or reachable from a button).
2. From the **Toolbox > Controls** drag the **HTML browser** (web control) object onto the screen and size it to the
   full screen (800x480 on a 7 inch panel; the page is sized for that).
3. Select the object. In **Properties > Properties > General** set the **URL** to
   `http://<host>:8080/?step=http`. If your version has a "Show address bar" or "Allow navigation" property,
   leave the defaults.
4. Compile the project and **download** it to the panel (or start the runtime in the simulator only for a first
   sanity check; the real test must run on the panel).
5. Open the screen on the panel. The page appears with a header line showing how it was opened
   (`http://<host>:8080`) and four buttons: Engine, WebSocket, Touch, Load.

Notes: the object may be called "HTML browser", "Web control" or "WebBrowser" depending on the version. If the
panel's browser object is not licensed or enabled, the screen stays blank: record that as the result of step 1.

## Test sequence

Add a text tag later for step 4. Every URL carries `?step=<label>`; the summary needs these labels, so keep them
exactly. Timings below are the defaults; shorten them with `&ws=<seconds>` and `&load=<seconds>` for a dry run
(for example `?step=http&ws=60&load=60`).

1. **http (about 5 minutes).** URL `http://<host>:8080/?step=http`. On the Engine view check that the page shows
   the user agent and yes/no for each feature. Open the Touch view: tap the grey box a few times, do a long press
   (hold about 1 s), a double tap, scroll the list, tap the text field and press **KB opened** or **KB not**
   depending on whether the panel's on-screen keyboard appeared. Then run the long tests (steps 2 and 3).
2. **WebSocket, 30 minutes.** WebSocket view, press **Start**, leave the screen untouched. It echoes every
   250 ms and shows round-trip min/avg/p99/max, drops and reconnects. Do this first without any disturbance for
   the full 30 minutes. Then press Start again and, **by hand**: cut the network (unplug the panel cable for
   about 30 seconds, plug it back), wait for the page to reconnect; then stop the server (Ctrl+C), wait a minute,
   start it again; reconnects should show up as counted reconnects and the run should resume.
3. **Load, 1 hour.** Load view, **Start**. 50 values update 10 times a second; watch the fps and render lag
   shown on screen and whether the panel stays responsive (touch other screens afterwards). Note any memory
   warning, browser restart or panel diagnostic message and the time it appeared.
4. **https and certificate.** Stop the other tests first (press Stop, or just reload).
   a. `https://<host>:8443/?step=https-selfsigned` without importing the certificate: does the page open, and does
      the WebSocket (press Start in the WebSocket view to open wss) connect? Record what the panel shows if it refuses.
   b. In TIA Portal / the panel's certificate management, import `certs/server.crt` as a trusted
      certificate (Unified panels: device settings / Certificate manager; check the fingerprint printed by the
      server). Download or restart as needed, then open `https://<host>:8443/?step=https-imported`.
   Run at least the WebSocket test for a couple of minutes in each case.
5. **URL from a tag.** Create a WString tag whose value is `http://<host>:8080/?step=tag` (or the https URL that
   worked) and bind the object's URL property to the tag (dynamize the URL property with the tag). Change the tag
   value at runtime (for example from an I/O field) and check the browser follows. The server log and the
   results show whether the page was requested.
6. **Behaviour around WinCC.** Open the page with `&auto=1` added (`?step=http&auto=1`), so the WebSocket and load
   tests restart by themselves after any reload. Note the wall-clock time of each action:
   - switch to another screen and back (does the page reload? the load counter in the header increases);
   - let the screensaver start and wake the panel;
   - restart the panel (power cycle or runtime restart).
   After each, look at the header (`page loads: N`). The summary reconstructs all of it from the server log.

The header line always shows the scheme and port the page was opened with, a page-load counter (kept in the
browser's localStorage when available) and how many result messages are queued or failed. Results that cannot be
sent are queued in memory and re-sent later.

## What to send back

On the host, after the tests:

```
python summarize.py
```

It prints a Markdown summary and writes `results/summary.md`. It answers: http works, https self-signed without
and with the certificate imported, URL from a tag, WebSocket stability with RTT statistics, load test fps and
render lag, page reloads and gaps around screen changes, screensaver and restart, and whether the keyboard opens.
**Send back two things: `results/summary.md` and the raw `results/*.jsonl` files.** Please add your own notes:
panel model and firmware/TIA version, anything the panel displayed (errors, memory warnings), and the exact times
of the manual actions.

## Page parameters

`?step=<label>` result label, `ws=<seconds>` (default 1800), `load=<seconds>` (default 3600), `n=<values>`
(50), `hz=<rate>` (10), `auto=1` start both long tests on load.

## Tests

```
docker build -t hmi-panel-check . && docker run --rm -v "$PWD":/app -w /app hmi-panel-check \
  sh -c "pip install pytest && python -m pytest -q tests"
```
