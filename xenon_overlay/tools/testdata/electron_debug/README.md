# Electron Host debugger smoke test

Use Node.js 22 or newer and a built Host with Xenon enabled. Run from the
Chromium source root.

```powershell
node xenon_overlay/tools/testdata/electron_debug/run.cjs out/Release_64/xlb153.exe
```

The test opens the fixture in an isolated temporary profile.
`--remote-debugging-port=0` gives the test client an available local CDP port.
The test checks a renderer breakpoint, reads the Main entry and a CommonJS
dependency loaded before attachment, checks that Main rejects expression
evaluation, and verifies both default target names in `chrome://inspect`.
Browser logs and the profile are kept in the printed temporary directory.
