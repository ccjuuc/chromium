#!/usr/bin/env node
// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
'use strict';

const assert = require('node:assert/strict');
const {spawn} = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {setTimeout: delay} = require('node:timers/promises');

const appName = require('./package.json').productName;
const requestTimeout = 5000;

async function until(description, probe, timeout = requestTimeout) {
  const deadline = Date.now() + timeout;
  do {
    const result = await probe();
    if (result) return result;
    await delay(50);
  } while (Date.now() < deadline);
  throw new Error('Timed out waiting for ' + description);
}

class CdpSession {
  constructor(url) {
    this.socket = new WebSocket(url);
    this.nextId = 1;
    this.pending = new Map();
    this.events = [];
    this.socket.addEventListener('message', ({data}) => {
      const message = JSON.parse(data);
      if (message.method) this.events.push(message);
      this.pending.get(message.id)?.(message);
    });
  }

  async connect() {
    await until('WebSocket connection', () => {
      assert(this.socket.readyState < WebSocket.CLOSING, 'WebSocket failed to open');
      return this.socket.readyState === WebSocket.OPEN;
    });
  }

  async command(method, params = {}) {
    const id = this.nextId++;
    let reply;
    this.pending.set(id, message => { reply = message; });
    try {
      this.socket.send(JSON.stringify({id, method, params}));
      await until(method + ' response', () => {
        assert(reply || this.socket.readyState === WebSocket.OPEN,
               'WebSocket closed during ' + method);
        return reply;
      });
      if (reply.error) {
        throw Object.assign(new Error(method + ': ' + reply.error.message), {
          code: reply.error.code,
        });
      }
      return reply.result;
    } finally {
      this.pending.delete(id);
    }
  }

  event(method, matches = () => true) {
    return until(method + ' event', () => {
      const match = this.events.find(event => event.method === method &&
                                            matches(event.params));
      return match?.params;
    });
  }

  close() {
    this.socket.close();
  }
}

async function getJson(endpoint, route) {
  const response = await fetch(endpoint + route, {
    signal: AbortSignal.timeout(requestTimeout),
  });
  assert(response.ok, `${route} returned HTTP ${response.status}`);
  return response.json();
}

function isAppPage(target) {
  return target.type === 'page' &&
         URL.canParse(target.url) &&
         new URL(target.url).pathname.endsWith('/electron_debug/index.html');
}

function isMainTarget(target) {
  return target.type === 'node' && target.title.includes('Electron Main') &&
         target.title.includes(appName);
}

async function sourceFor(session, name) {
  const script = await session.event('Debugger.scriptParsed', event =>
    event.url.replaceAll('\\', '/').endsWith('/electron_debug/' + name));
  const {scriptSource} = await session.command('Debugger.getScriptSource', {
    scriptId: script.scriptId,
  });
  return {script, scriptSource};
}

async function checkBreakpoint(session, source, marker, expression, expected) {
  const lineNumber = source.scriptSource.split('\n').findIndex(
      line => line.includes(marker));
  assert(lineNumber >= 0, 'Missing source marker ' + marker);
  const {breakpointId} = await session.command('Debugger.setBreakpoint', {
    location: {scriptId: source.script.scriptId, lineNumber},
  });
  const evaluation = session.command('Runtime.evaluate', {
    expression,
    returnByValue: true,
  });
  const resume = async () => {
    const paused = await session.event('Debugger.paused');
    await session.command('Debugger.resume');
    assert(paused.hitBreakpoints.includes(breakpointId), 'Unexpected breakpoint');
  };
  const [reply] = await Promise.all([evaluation, resume()]);
  assert.equal(reply.exceptionDetails, undefined);
  assert.equal(reply.result.value, expected);
}

async function checkLocalInspect(endpoint, sessions, mainTargetId) {
  const version = await getJson(endpoint, '/json/version');
  const browserSession = new CdpSession(version.webSocketDebuggerUrl);
  sessions.push(browserSession);
  await browserSession.connect();
  const url = 'chrome://inspect/#pages';
  const {targetId} = await browserSession.command('Target.createTarget', {url});
  const inspectPage = await until('chrome://inspect target', async () => {
    const targets = await getJson(endpoint, '/json/list');
    return targets.find(target => target.id === targetId && target.url === url);
  });
  const inspectSession = new CdpSession(inspectPage.webSocketDebuggerUrl);
  sessions.push(inspectSession);
  await inspectSession.connect();
  await until('Electron targets in chrome://inspect', async () => {
    const reply = await inspectSession.command('Runtime.evaluate', {
      expression: `(() => {
        const pages = document.getElementById('pages-list');
        const others = document.getElementById('others-list');
        if (!pages || !others || !pages.querySelector('.row')) return null;
        const rows = list => Array.from(list.querySelectorAll('.row'));
        const main = rows(pages).find(
            row => row.targetId === ${JSON.stringify(mainTargetId)});
        const mainName = main?.querySelector('.name')?.textContent || '';
        const mainActions = Array.from(main?.querySelectorAll('.action') || [],
            action => action.textContent);
        return {
          main: mainName.includes('Electron Main') &&
              mainName.includes(${JSON.stringify(appName)}),
          mainOnlyInPages: !rows(others).some(
              row => row.targetId === ${JSON.stringify(mainTargetId)}),
          mainActions: mainActions.length === 1 && mainActions[0] === 'inspect',
          renderer: rows(pages).some(row => {
            const name = row.querySelector('.name')?.textContent || '';
            return name.includes('Electron Renderer') &&
                name.includes(${JSON.stringify(appName)});
          }),
        };
      })()`,
      returnByValue: true,
    });
    assert.equal(reply.exceptionDetails, undefined);
    const result = reply.result.value;
    return result?.main && result.mainOnlyInPages && result.mainActions &&
        result.renderer;
  });
}

async function checkApp(executable, output) {
  const profile = path.join(output, 'profile');
  const log = fs.openSync(path.join(output, 'browser.log'), 'wx');
  const switches = [
    '--headless=new',
    '--remote-debugging-port=0',
    '--user-data-dir=' + profile,
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-gpu',
    '--enable-logging=stderr',
    '--xenon-electron-app=' + __dirname,
  ];
  const browser = spawn(executable, switches, {
    cwd: path.dirname(executable),
    windowsHide: true,
    stdio: ['ignore', log, log],
  });
  let launchError;
  browser.on('error', error => { launchError = error; });
  const exited = new Promise(resolve => browser.once('close', resolve));
  let endpoint;
  const sessions = [];
  try {
    const portFile = path.join(profile, 'DevToolsActivePort');
    const port = await until('DevTools port', () => {
      if (launchError) throw launchError;
      assert.equal(browser.exitCode, null, 'Browser exited during startup');
      if (!fs.existsSync(portFile)) return;
      const port = Number(fs.readFileSync(portFile, 'utf8').split('\n')[0]);
      return Number.isInteger(port) && port > 0 ? port : undefined;
    }, 15000);
    endpoint = 'http://127.0.0.1:' + port;
    const targets = await until('Electron Main and Renderer targets', async () => {
      const targets = await getJson(endpoint, '/json/list');
      return targets.some(isAppPage) && targets.some(isMainTarget) && targets;
    }, 15000);
    const page = targets.find(isAppPage);
    assert(page.title.includes('Electron Renderer') && page.title.includes(appName),
           'Unexpected renderer target title: ' + page.title);
    const renderer = new CdpSession(page.webSocketDebuggerUrl);
    sessions.push(renderer);
    await renderer.connect();
    await renderer.command('Debugger.enable');
    const rendererSource = await sourceFor(renderer, 'renderer.js');
    await checkBreakpoint(renderer, rendererSource, 'const rendererBreakpoint',
                          'globalThis.xenonDebugRendererProbe()', 43);
    const mainTarget = targets.find(isMainTarget);
    const main = new CdpSession(mainTarget.webSocketDebuggerUrl);
    sessions.push(main);
    await main.connect();
    await main.command('Debugger.enable');

    const entry = await sourceFor(main, 'main.cjs');
    assert(entry.scriptSource.includes("require('./nested.cjs')"));
    const nested = await sourceFor(main, 'nested.cjs');
    assert(nested.scriptSource.includes("module.exports = 'Xenon Debug Smoke Window'"));
    await assert.rejects(main.command('Runtime.evaluate', {expression: '0'}),
                         {code: -32601});
    await checkLocalInspect(endpoint, sessions, mainTarget.id);
    console.log('Main sources, renderer breakpoint and local target list verified');
  } finally {
    for (const session of sessions) session.close();
    if (endpoint && browser.exitCode === null && browser.signalCode === null) {
      let browserSession;
      try {
        const version = await getJson(endpoint, '/json/version');
        browserSession = new CdpSession(version.webSocketDebuggerUrl);
        await browserSession.connect();
        await browserSession.command('Browser.close');
      } catch {
        // Browser.close may close the connection before its response arrives.
      } finally {
        browserSession?.close();
      }
    }
    if (await Promise.race([exited.then(() => false), delay(3000, true)])) {
      browser.kill();
      await exited;
    }
    fs.closeSync(log);
  }
}

async function run() {
  assert.equal(process.argv.length, 3, 'Usage: node run.cjs <host executable>');
  const executable = path.resolve(process.argv[2]);
  fs.accessSync(executable);
  const output = fs.mkdtempSync(path.join(os.tmpdir(), 'xenon-electron-debug-'));
  console.log('Browser logs and profiles: ' + output);
  await checkApp(executable, output);
}

run().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
