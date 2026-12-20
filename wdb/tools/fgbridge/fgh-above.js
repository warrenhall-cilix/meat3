// false: the game stays in real fullscreen and a KWin window rule (layer=overlay, forced, for window class fghelper.exe) holds the
// helper above it. That is the arrangement to use: exact geometry, nothing done to the game's window. true is the older fallback
// (game taken out of fullscreen); on the rig it left the game 32 px off the monitor and the window sizes unstable (2026-12-14).
var TAKE_OUT_OF_FULLSCREEN = false;
// KWin script for the AMD frame-gen helper window (tools/fghelper under Wine):
//  - keep it above the panels: panels and keep-above windows share one layer, so it is raised again at every focus change;
//  - never let it keep keyboard focus: when it becomes the active window, focus goes back to the window that had it before
//    (the game). The game then holds the pointer as usual, so clicks do not land on the helper.
function isHelper(w) { return w && /^(fghelper|twviewer)/.test(String(w.resourceClass).toLowerCase()) && w.width > 100; }   // AMD's helper, the built-in viewer
var last = null;
function lift() {
    var l = workspace.windowList();
    for (var i = 0; i < l.length; i++) if (isHelper(l[i])) { l[i].keepAbove = true; l[i].skipTaskbar = true; l[i].skipSwitcher = true; l[i].skipPager = true; workspace.raiseWindow(l[i]); }
}
// The helper's window is a click-through sheet over the whole monitor, held above everything by the window rule. While the
// game is not the active window it must not cover the other programs (seen 2026-12-19: the game's picture stayed over Firefox
// and Slack after switching away). It is made fully transparent then, not minimised or unmapped: AMD's swapchain keeps running
// and nothing is done to the Wine window itself.
function showHelpers(on) {
    var l = workspace.windowList();
    for (var i = 0; i < l.length; i++) if (isHelper(l[i]) && l[i].opacity !== (on ? 1 : 0)) { l[i].opacity = on ? 1 : 0; print("WDBFGH helper " + (on ? "shown" : "hidden")); }
}
// Only over a window that fills the helper's place: a launcher window in front of the game (The Witcher 3) must stay visible.
function covers(g) {
    if (!isGame(g)) return false;
    if (g.fullScreen) return true;
    var l = workspace.windowList();
    for (var i = 0; i < l.length; i++) if (isHelper(l[i])) {
        var a = g.frameGeometry, b = l[i].frameGeometry;
        return a.x <= b.x + 4 && a.y <= b.y + 4 && a.x + a.width >= b.x + b.width - 4 && a.y + a.height >= b.y + b.height - 4;
    }
    return false;
}
function findGame() {
    var l = workspace.windowList();
    for (var i = 0; i < l.length; i++) if (String(l[i].resourceClass).indexOf("steam_app_") === 0 && l[i].width > 100) return l[i];
    return null;
}
// KWin stacks an active fullscreen window above keep-above windows, so the game would cover the helper. Take the game out of
// fullscreen and make it a borderless window exactly over its monitor; again whenever the game goes back to fullscreen.
function isGame(w) { return w && String(w.resourceClass).indexOf("steam_app_") === 0 && w.width > 100; }
function unfull(w) {
    if (!TAKE_OUT_OF_FULLSCREEN || !isGame(w) || w.deleted) return;
    if (w.fullScreen) { w.fullScreen = false; print("WDBFGH game taken out of fullscreen"); }
    // Not moved from here: setting frameGeometry broke the game's pointer lock (measured 2026-12-14: the pointer left the
    // window after a click; without this one line it stayed). xpass --place-class moves it by an X request instead.
}
function watchGame(w) {
    if (!isGame(w)) return;
    unfull(w);
    workspace.activeWindow = w;      // a new game window takes the keyboard and mouse
    w.fullScreenChanged.connect(function () { unfull(w); lift(); showHelpers(covers(workspace.activeWindow)); });
    w.frameGeometryChanged.connect(function () { if (workspace.activeWindow === w) showHelpers(covers(w)); });
}
(function () { var l = workspace.windowList(); for (var i = 0; i < l.length; i++) watchGame(l[i]); })();
workspace.windowAdded.connect(function (w) { if (isHelper(w)) { lift(); showHelpers(covers(workspace.activeWindow)); } watchGame(w); });
workspace.windowActivated.connect(function (w) {
    // conhost.exe: the console window Wine opens for a console program. It took the focus at start (probe, 2026-12-14).
    if (isHelper(w) || (w && String(w.resourceClass).toLowerCase() === "conhost.exe" && findGame())) {
        var back = findGame() || ((last && !last.deleted) ? last : null);   // the game first: it started unfocused otherwise (the tester, 2026-12-14)
        print("WDBFGH helper got focus, giving it back to " + (back ? back.resourceClass : "nobody"));
        if (back) workspace.activeWindow = back;
    } else if (w) { last = w; }
    lift();
    if (!isHelper(w)) showHelpers(covers(w));
});
last = isHelper(workspace.activeWindow) ? findGame() : workspace.activeWindow;
if (isHelper(workspace.activeWindow) && last) workspace.activeWindow = last;
lift();
showHelpers(covers(workspace.activeWindow));
