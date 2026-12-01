'use strict';

const {app, BrowserWindow} = require('electron');

const startupTitle = require('./nested.cjs');

let window;
app.whenReady().then(async () => {
  window = new BrowserWindow({
    title: startupTitle,
    show: false,
    webPreferences: {backgroundThrottling: false},
  });
  await window.loadFile('index.html');
}).catch(error => {
  console.error('Xenon debug smoke startup failed', error);
});
