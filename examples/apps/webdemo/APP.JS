var n = 0;
var out = document.getElementById("out");
var bridge = document.getElementById("bridge");
var log = [];
function say(msg){ log.push(msg); bridge.textContent = log.join(" | "); }
out.textContent = "script ran (app.js via Husser)";
document.getElementById("count").addEventListener("click", function () {
    n = n + 1;
    document.getElementById("count").textContent = "Count: " + n;
});
document.getElementById("swap").addEventListener("click", function () {
    out.textContent = "swapped by script at count " + n;
});

/* phase 3/4 bridge: storage round-trip + file write/read + keys on load */
amdroid.storage.get("visits").then(function (v) {
    var c = v === null ? 0 : parseInt(v, 10);
    return amdroid.storage.set("visits", String(c + 1)).then(function () { return c + 1; });
}).then(function (c) {
    return amdroid.storage.writeFile("hello.txt", "written by the page")
        .then(function () { return amdroid.storage.readFile("hello.txt"); })
        .then(function (t) { return { c: c, t: t }; });
}).then(function (r) {
    return amdroid.storage.keys().then(function (ks) {
        say("storage: visits=" + r.c + " file=" + r.t + " keys=" + ks.join(","));
    });
}).catch(function (e) {
    say("storage failed: " + e);
});

/* phase 5: <canvas> 2d — gradient, arc, polyline, text, drawImage, snapshot */
var cv = document.getElementById("plot");
var g = cv.getContext("2d");
var grad = g.createLinearGradient(0, 0, 0, 180);
grad.addColorStop(0, "#20354a");
grad.addColorStop(1, "#0d1620");
g.fillStyle = grad;
g.fillRect(0, 0, 320, 180);
g.fillStyle = "#ffcc55";
g.beginPath();
g.arc(60, 55, 26, 0, Math.PI * 2);
g.fill();
g.strokeStyle = "#7cc4ff";
g.lineWidth = 3;
g.beginPath();
g.moveTo(20, 150);
g.lineTo(90, 110);
g.lineTo(160, 130);
g.lineTo(230, 70);
g.lineTo(300, 90);
g.stroke();
g.fillStyle = "#ffffff";
g.font = "16px sans-serif";
g.fillText("canvas works", 20, 165);
/* curves, dashes, radial gradient, rounded rect, shadow, pattern */
g.strokeStyle = "#ff88aa";
g.beginPath();
g.moveTo(200, 150);
g.bezierCurveTo(220, 110, 260, 170, 300, 130);
g.stroke();

g.strokeStyle = "#88ff88";
g.setLineDash([6, 4]);
g.beginPath();
g.moveTo(20, 100);
g.lineTo(300, 100);
g.stroke();
g.setLineDash([]);

var rg = g.createRadialGradient(160, 55, 4, 160, 55, 40);
rg.addColorStop(0, "#ffffff");
rg.addColorStop(1, "#203040");
g.fillStyle = rg;
g.beginPath();
g.arc(160, 55, 40, 0, Math.PI * 2);
g.fill();

g.fillStyle = "#44aaff";
g.beginPath();
g.roundRect(230, 20, 70, 28, 8);
g.fill();

g.shadowColor = "rgba(0,0,0,0.8)";
g.shadowBlur = 5;
g.shadowOffsetX = 4;
g.shadowOffsetY = 4;
g.fillStyle = "#ffcc55";
g.fillRect(240, 60, 60, 18);
g.shadowColor = "rgba(0,0,0,0)";

var tile = document.createElement("canvas");
tile.width = 12;
tile.height = 12;
var tg = tile.getContext("2d");
tg.fillStyle = "#ff8800";
tg.fillRect(0, 0, 6, 6);
tg.fillRect(6, 6, 6, 6);
var pat = g.createPattern(tile, "repeat");
g.fillStyle = pat;
g.fillRect(0, 118, 60, 30);

document.getElementById("copy").getContext("2d").drawImage(cv, 0, 0);
document.getElementById("snap").src = cv.toDataURL();

/* electron shim: ipc answered by the app's Fuss code, contextBridge, require */
contextBridge.exposeInMainWorld("demoApi", { ping: function () { return "pong"; } });
var eshim = " cb:" + window.demoApi.ping() +
    " req:" + (require("electron").ipcRenderer === ipcRenderer);
ipcRenderer.invoke("add", 2, 3).then(function (r) {
    say("ipc add: " + r + eshim);
}).catch(function (e) {
    say("ipc failed: " + e + eshim);
});

/* rAF animation: a red square sweeping along the bottom (dirty → relayout) */
var ax = 0;
function anim() {
    g.fillStyle = "#ff4444";
    g.fillRect(ax, 158, 8, 8);
    ax = (ax + 3) % 312;
    requestAnimationFrame(anim);
}
requestAnimationFrame(anim);

/* phase 4: OS notification (island card), no permission needed */
document.getElementById("ping").addEventListener("click", function () {
    amdroid.notify("WebDemo", "hello from the web page").then(function (ok) {
        say(ok ? "notified" : "notify failed");
    });
});

/* system dialog, drawn by the OS (needs the system permission) */
document.getElementById("ask").addEventListener("click", function () {
    amdroid.dialog.confirm("WebDemo asks", "May the web page delete nothing at all?").then(function (yes) {
        say(yes ? "OS dialog answered: yes" : "OS dialog answered: no");
    }).catch(function (e) {
        say("dialog failed: " + e);
    });
});

/* custom channel, answered by this app's Fuss code (aw_web_reply) */
document.getElementById("score").addEventListener("click", function () {
    amdroid.invoke("score", {round: n}).then(function (s) {
        var r = JSON.parse(s);
        say("app answered: points=" + r.points);
    }).catch(function (e) {
        say("score failed: " + e);
    });
});
