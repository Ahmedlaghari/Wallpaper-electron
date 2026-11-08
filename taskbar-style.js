// Taskbar styling (Windows only).
//
// native/bin/taskbar-helper.exe does the work: it re-applies the taskbar's
// accent (Explorer resets it on every repaint) and, on Windows 11, loads
// LiveWallpaperTAP.dll into Explorer to hide the taskbar's own XAML
// background, which otherwise covers the accent.  The helper is controlled
// through stdin, one "<accentState> <abgrColor>" line per change, and
// restores the normal taskbar when told to exit or when stdin closes (so a
// crash of this app also puts the taskbar back).

const { spawn } = require("child_process");
const fs   = require("fs");
const path = require("path");

const STYLES = ["default", "clear", "blur", "acrylic", "opaque"];

const DEFAULTS = {
    taskbarStyle:   "default",
    taskbarColor:   "#000000",
    taskbarOpacity: 0.5,
};

// ACCENT_STATE values understood by SetWindowCompositionAttribute.
const ACCENT = { clear: 2, blur: 3, acrylic: 4, opaque: 1 };

let nativeDir = null;   // where taskbar-helper.exe and the DLL ship
let stateDir  = null;   // writable folder for the DLL copy Explorer loads
let helper = null;
let lastCommand = null;

function configure({ binDir, dataDir }) {
    nativeDir = binDir;
    stateDir  = dataDir;
}

function clamp01(n) {
    n = Number(n);
    return Number.isFinite(n) ? Math.min(1, Math.max(0, n)) : DEFAULTS.taskbarOpacity;
}

// "#rrggbb" + opacity -> 0xAABBGGRR, the byte order the accent API expects.
function toAbgr(hex, opacity) {
    const m = /^#?([0-9a-f]{6})$/i.exec(String(hex || "").trim());
    const rgb = m ? m[1] : "000000";
    const r = parseInt(rgb.slice(0, 2), 16);
    const g = parseInt(rgb.slice(2, 4), 16);
    const b = parseInt(rgb.slice(4, 6), 16);
    const a = Math.round(clamp01(opacity) * 255);
    return ((a << 24) | (b << 16) | (g << 8) | r) >>> 0;
}

function commandFor(config) {
    const style = STYLES.includes(config.taskbarStyle) ? config.taskbarStyle : "default";
    const color = config.taskbarColor || DEFAULTS.taskbarColor;
    switch (style) {
        case "clear":   return `${ACCENT.clear} 0`;
        case "blur":    return `${ACCENT.blur} 0`;
        // Acrylic ignores a fully transparent tint, so keep a sliver of alpha.
        case "acrylic": return `${ACCENT.acrylic} ${toAbgr(color, Math.max(0.01, clamp01(config.taskbarOpacity)))}`;
        case "opaque":  return `${ACCENT.opaque} ${toAbgr(color, 1)}`;
    }
    return "0 0";
}

// Explorer keeps the DLL it loads locked until Explorer restarts, which would
// block app updates from replacing it.  Hand Explorer a copy named after the
// DLL's content instead, so a new version simply gets a new file.
function prepareTapDll() {
    const source = path.join(nativeDir, "LiveWallpaperTAP.dll");
    if (!fs.existsSync(source)) return "";
    try {
        const stat = fs.statSync(source);
        const target = path.join(stateDir, `LiveWallpaperTAP-${stat.size}-${Math.round(stat.mtimeMs)}.dll`);
        if (!fs.existsSync(target)) {
            fs.mkdirSync(stateDir, { recursive: true });
            fs.copyFileSync(source, target);
            // Drop older copies Explorer no longer holds (locked ones just fail).
            for (const name of fs.readdirSync(stateDir)) {
                if (/^LiveWallpaperTAP-.*\.dll$/i.test(name) && path.join(stateDir, name) !== target) {
                    try { fs.unlinkSync(path.join(stateDir, name)); } catch {}
                }
            }
        }
        return target;
    } catch (e) {
        console.error("[taskbar] could not prepare add-on DLL:", e.message);
        return source;
    }
}

function startHelper() {
    if (helper) return helper;
    const exe = path.join(nativeDir, "taskbar-helper.exe");
    if (!fs.existsSync(exe)) {
        console.error("[taskbar] helper not found at", exe);
        return null;
    }
    const child = spawn(exe, [prepareTapDll()], { windowsHide: true, stdio: ["pipe", "ignore", "pipe"] });
    child.stderr.on("data", d => console.error("[taskbar]", String(d).trim()));
    child.on("error", e => console.error("[taskbar] helper failed to start:", e.message));
    child.on("exit", code => {
        if (helper === child) { helper = null; lastCommand = null; }
        if (code) console.warn("[taskbar] helper exited with code", code);
    });
    child.stdin.on("error", () => {});
    helper = child;
    return child;
}

function applyTaskbarStyle(config) {
    if (process.platform !== "win32" || !nativeDir) return;
    const command = commandFor(config || {});
    if (command === lastCommand) return;

    // Nothing to undo and nothing to do: don't start the helper at all.
    if (command === "0 0" && !helper) { lastCommand = command; return; }

    const child = startHelper();
    if (!child) return;
    lastCommand = command;
    child.stdin.write(command + "\n");
}

// Restore the normal taskbar and stop the helper (called on quit).
function restoreTaskbarStyle() {
    const child = helper;
    if (!child) return;
    helper = null;
    lastCommand = null;
    try { child.stdin.end("exit\n"); } catch {}
}

module.exports = { DEFAULTS, STYLES, configure, applyTaskbarStyle, restoreTaskbarStyle };
