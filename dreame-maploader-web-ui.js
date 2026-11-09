const http = require('http');
const querystring = require("querystring");
const process = require("process");
const child_process = require("child_process");
const fs = require("fs");
const os = require("os");
const path = require("path");

///////////////////
// CONFIGURATION //
///////////////////

const args = process.argv.slice(2).reduce((acc, arg) => {
  const [key, value] = arg.split('=');
  if (key && value) { acc[key.replace(/^--/, '')] = value; }
  return acc;
}, {});
if (isNaN(parseInt(args.port)) || !args.save_path || !args.valetudo_port) {
    console.error(`usage: ${process.argv[0]} --port=80 --save_path=/data/saved_maps --valetudo_port=3000`);
    process.exit(1);
}

// files and folders that make up a map, for each supported model - based on https://github.com/pkoehlers/maploader/blob/a89216c80fd7ff4a64b13ce156fcd68c2921cc70/robot/robot_models.go, but other models can also be added by taking a diff before/after performing a mapping pass, and seeing what files changed
const L10_MAP_PATHS = ["/data/ri", "/data/map", "/data/DivideMap", "/data/config/ava/mult_map.json"];
const D9_MAP_PATHS = ["/data/ri", "/data/map", "/data/DivideMap", "/data/DivideDebug", "/data/config/ava/mult_map.json", "/data/log/map_info.bin"];
const F9_MAP_PATHS = ["/data/log/ri", "/data/DivideMap", "/data/config/ava/mult_map.json", "/data/log/map_info.bin", "/data/log/slam.db"];
const ROBOT_MODELS = [  // `code` is the robot's model code, as found in /etc/os-release and at the start of its hostname (e.g., "r2228_release")
    {name: "Dreame L10S Ultra", code: "r2228", mapPaths: L10_MAP_PATHS},
    {name: "Dreame L10 Pro", code: "p2029", mapPaths: L10_MAP_PATHS},
    {name: "Dreame D10S Plus", code: "r2240", mapPaths: L10_MAP_PATHS},
    {name: "Dreame D10S Pro", code: "r2250", mapPaths: L10_MAP_PATHS},
    {name: "Mova P10 Pro Ultra", code: "r2491", mapPaths: L10_MAP_PATHS},
    {name: "Dreame D9", code: "p2009", mapPaths: D9_MAP_PATHS},
    {name: "Dreame D9 Pro", code: "p2187", mapPaths: D9_MAP_PATHS},
    {name: "Dreame W10", code: "p2027", mapPaths: D9_MAP_PATHS},
    {name: "Dreame X40", code: "r2416", mapPaths: D9_MAP_PATHS},
    {name: "Xiaomi Mi Robot Vacuum-Mop 2 Ultra", code: "p2150", mapPaths: D9_MAP_PATHS},
    {name: "Dreame F9", code: "p2008", mapPaths: F9_MAP_PATHS},
];

function detectModelCode() {
    try {  // Dreame firmware stores product info as JSON in /etc/os-release, e.g. {"product": "r2228", ...}
        const product = JSON.parse(fs.readFileSync("/etc/os-release", "utf8")).product;
        if (typeof product === "string" && product) { return product; }
    } catch (e) {}
    return os.hostname().split("_")[0];  // fall back to the hostname, which is of the form "r2228_release" by default
}

const modelCode = detectModelCode();
let ROBOT = ROBOT_MODELS.find(model => model.code === modelCode);
if (ROBOT) {
    console.log(`detected robot model ${ROBOT.name} (model code ${modelCode})`);
} else {
    // unknown model: guess based on which map files exist, trying the models with the most map files first, so a model whose map files are a subset of another model's map files doesn't get chosen too early, which could cause saved maps to be incomplete
    ROBOT = [...ROBOT_MODELS].sort((a, b) => b.mapPaths.length - a.mapPaths.length).find(model => model.mapPaths.every(p => fs.existsSync(p)));
    if (!ROBOT) {
        console.error(`unsupported robot model (model code ${modelCode} is not supported, and the map files don't match any supported model)`);
        process.exit(1);
    }
    console.warn(`unknown model code ${modelCode}, guessing that it works like a ${ROBOT.name} based on which map files exist`);
}
const MAP_PATHS = ROBOT.mapPaths;
const PORT = args.port;
const SAVE_PATH = args.save_path;
const VALETUDO_PORT = args.valetudo_port;
const READY_TIMEOUT_MS = 5 * 60 * 1000;  // give up waiting for the robot to become ready after loading a map after this long

// state of the most recent map load: "idle" (no map loaded since startup), "starting" (map files swapped, waiting for the robot's processes to come back up), "ready", or "failed"
let loadStatus = {state: "idle", mapName: null, message: ""};
const isLoading = () => loadStatus.state === "starting";

http.createServer((req, res) => {
    console.log(req.method, req.url);
    const reqPath = new URL(req.url, "http://localhost").pathname;
    switch (req.method) {
        case "GET": {
            if (reqPath === "/status") {
                res.writeHead(200, {'Content-Type': 'application/json'}); res.end(JSON.stringify(loadStatus));
                break;
            }
            res.writeHead(200, {'Content-Type': 'text/html'}); res.end(`
            <!DOCTYPE html>
            <html lang="en">
            <head>
                <meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1.0">
                <title>Map Loader</title>
                <style>
                    * { box-sizing: border-box; }
                    html { height: 100%; }
                    body { height: 100%; padding: 0; margin: 0; display: flex; flex-direction: column; overflow: hidden; font-family: sans-serif; }
                    nav { display: flex; font-weight: bold; }
                    nav label { display: block; text-align: center; padding: 1em; flex: 1 1; border-top: 1px solid gray; }
                    nav label:not(:first-of-type) { border-left: 1px solid gray; }
                    nav input:checked + label { border-top: 5px solid gray;}
                    nav input { display: none; }
                    section { display: none; flex: 1 1; overflow: scroll; }
                    iframe { background: red; display: block; width: 100%; height: 100%; }
                </style>
            </head>
            <body>
                <section id="tab_valetudo">
                    <iframe id="valetudo-web-ui" src="" frameborder="0"></iframe>
                    <script>document.getElementById("valetudo-web-ui").setAttribute("src", "http://" + window.location.hostname + ":${VALETUDO_PORT}");</script>
                </section>
                <section id="tab_drive">
                    <div style="display: flex; flex-direction: column; height: 100%">
                        <iframe id="go2rtc-stream" src="" frameborder="0" style="flex: 1 1; z-index: 1"></iframe>
                        <script>document.getElementById("go2rtc-stream").setAttribute("src", "http://" + window.location.hostname + ":1984/stream.html?src=tcp_magic");</script>
                        <iframe id="valetudo-manual-control-ui" src="" frameborder="0" style="height: 35em; margin-top: -4em"></iframe>
                        <script>document.getElementById("valetudo-manual-control-ui").setAttribute("src", "http://" + window.location.hostname + ":${VALETUDO_PORT}/#/robot/manual_control");</script>
                    </div>
                </section>
                <section id="tab_maploader" style="padding: 1em;">
                    <h1>Load existing maps</h1>
                    ${listMaps().map(mapName => `<form action="/load/${mapName}" method="post"><button type="submit" style="width: 100%; margin-bottom: 0.5em; padding: 1em;">${mapName}</button></form>`).join("\n") || "<b>No maps available to load</b>"}
                    <p>NOTE: Only load maps while the robot is docked or idle - not while it's cleaning, returning to base, etc. Loading a map restarts the robot's software and Valetudo, which takes a little while - you'll be returned here automatically once the robot is ready again.</p>
                    <h1>Save current map</h1>
                    <p>Enter a name for the current map, of the form <code>[a-zA-Z0-9_]+</code>:</p>
                    <form action="/save" method="post" style="display: flex"><input type="text" name="mapName" placeholder="Map name" style="flex: 1 1; padding: 1em;" /><input type="submit" value="Save" style="padding: 1em;"/></form>
                    <h1>Instructions</h1>
                    <p>Usually, you're using this map loader to have the robot clean floors that are not the one containing the dock. Here's how to accomplish that:</p>
                    <ol>
                        <li>If this is your first time using this map loader UI, save a map for each floor that you intend to have the robot clean. After saving the already-mapped floor, you can move the robot to the next floor, then use the "Map" &rarr; "Mapping Pass" option in the Valetudo UI to generate that floor's map. Repeat until you've saved all of the floors.</li>
                        <li>Ensure the robot is docked. If the target floor's map isn't already loaded, use this map loader UI to load the target floor, and wait until it reports that the robot is ready.</li>
                        <li>Start a cleaning session using the Valetudo UI below. Within a few seconds of the robot leaving the dock, pause the cleaning session. If you don't get to it in time, it may start a new mapping pass - just go back to the previous step if that happens.</li>
                        <li>Manually move the robot to the target floor, and resume the cleaning session.</li>
                        <li>When the robot runs out of water or otherwise needs to return to the dock before completely cleaning the floor, the status will change to "RETURNING" and the robot will look for the dock. When this happens, pause the cleaning session, manually move the robot back into the dock, and unpause. The robot will obtain the resources it needs to continue cleaning. Within a few seconds of the robot leaving the dock again, pause the cleaning session and go back to step 4.</li>
                        <li>When the robot is finished cleaning, the status will also change to "RETURNING". At this point you can stop the cleaning session and manually move the robot back into the dock. You may also want to load the original map at this point, to prepare for the next cleaning session.</li>
                        <li>Repeat all of these steps for each floor that you need to clean.</li>
                    </ol>
                </section>
                <nav>
                    <input type="radio" checked="checked" name="tab" onclick="updateTabs()" id="valetudo" />
                    <label for="valetudo"> Valetudo UI</label>
                    <input type="radio" name="tab" onclick="updateTabs()" id="drive" />
                    <label for="drive">Drive</label>
                    <input type="radio" name="tab" onclick="updateTabs()" id="maploader" />
                    <label for="maploader">Map Loader</label>
                    <script>
                        function updateTabs() {
                            document.querySelectorAll('input[name="tab"]:not(:checked)').forEach(tab => document.getElementById("tab_" + tab.id).style.display = "none");
                            document.getElementById("tab_" + document.querySelector('input[name="tab"]:checked').id).style.display = "block";
                        }
                        window.addEventListener("load", updateTabs);
                    </script>
                </nav>
            </body>
            </html>
            `);
        } break;
        case "POST": {
            if (isLoading()) {  // saving or loading while the robot's processes are restarting could capture or clobber a half-loaded map
                res.writeHead(409, {'Content-Type': 'text/plain'}); res.end(`Map ${loadStatus.mapName} is still loading, try again once it's done.\n`);
                break;
            }
            if (reqPath === "/save") {
                let body = ""; req.on("data", chunk => body += chunk); req.on("end", () => {
                    const mapName = querystring.parse(body).mapName;
                    if (typeof mapName === "string" && /^\w+$/.test(mapName)) {
                        console.log("saving map", mapName);
                        try { saveMap(mapName); res.writeHead(200, {'Content-Type': 'text/html', 'Refresh': '3; url=/'}); res.end(`Saved map: ${mapName}. You will be redirected back to the homepage in 3 seconds.\n`); }
                        catch (e) { console.error("saving failed", e); res.writeHead(500, {'Content-Type': 'text/plain'}); res.end(`saving failed for map ${mapName}: ${e.message}\n`); }
                    } else {
                        res.writeHead(400, {'Content-Type': 'text/plain'}); res.end("Bad Request\n");
                    }
                });
            } else if (/^\/load\/(\w+)$/.test(reqPath)) {
                const mapName = reqPath.slice(6);
                console.log("loading map", mapName);
                try { loadMap(mapName); }
                catch (e) {
                    console.error("loading failed", e); loadStatus = {state: "failed", mapName, message: `Loading failed: ${e.message}`};
                    res.writeHead(500, {'Content-Type': 'text/plain'}); res.end(`Loading failed for map ${mapName}: ${e.message}\n`);
                    break;
                }
                // the robot's processes are now restarting in the background - show a page that polls /status until the robot is ready again, then returns to the homepage
                res.writeHead(200, {'Content-Type': 'text/html'}); res.end(`
                <!DOCTYPE html>
                <html lang="en">
                <head><meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1.0"><title>Loading map ${mapName}</title></head>
                <body style="font-family: sans-serif; padding: 1em;">
                    <h1>Loading map: ${mapName}</h1>
                    <p id="status">Restarting the robot's software...</p>
                    <p>You'll be returned to the homepage automatically once the robot is ready. <a href="/">Go back now</a></p>
                    <script>
                        async function poll() {
                            try {
                                const status = await (await fetch("/status")).json();
                                if (status.state === "ready") { document.getElementById("status").textContent = "Robot is ready!"; window.location.href = "/"; return; }
                                document.getElementById("status").textContent = status.message;
                                if (status.state === "failed") { return; }
                            } catch (e) {}  // ignore transient errors and keep polling
                            setTimeout(poll, 1000);
                        }
                        poll();
                    </script>
                </body>
                </html>
                `);
            } else {
                res.writeHead(404, {'Content-Type': 'text/plain'}); res.end('Not Found\n');
            }
        } break;
        default:
            res.writeHead(405, {'Content-Type': 'text/plain'}); res.end('Method Not Allowed\n');
    }
}).listen(PORT, () => console.log(`Server running at http://0.0.0.0:${PORT}/`));

function listMaps() {
    if (!fs.existsSync(SAVE_PATH)) { return []; }
    return fs.readdirSync(SAVE_PATH).map(mapFile => (mapFile.match(/(\w+)\.tar\.gz/) || [])[1]).filter(mapName => mapName);
}

function loadMap(mapName) {
    const mapPath = path.join(SAVE_PATH, `${mapName}.tar.gz`);
    if (!fs.existsSync(mapPath)) { throw new Error(`map ${mapName} does not exist`); }
    child_process.execSync("killall -9 valetudo"); child_process.execSync("/etc/rc.d/miio.sh stop"); child_process.execSync("killall -9 ava");  // stop processes that use the map
    MAP_PATHS.forEach(mapPath => { fs.rmSync(mapPath, {recursive: true, force: true}); });  // clear the old map
    child_process.execSync(`tar -xzf ${mapPath} -C /`); child_process.execSync("sync");  // load the new map
    child_process.spawn("/data/valetudo", {detached: true, stdio: 'ignore', env: {VALETUDO_CONFIG_PATH: "/data/valetudo_config.json"}}); child_process.spawn("sh", ["/etc/rc.d/miio.sh"], {detached: true, stdio: 'ignore'}); child_process.spawn("sh", ["/etc/rc.d/ava.sh"], {detached: true, stdio: 'ignore'});  // restart the processes we stopped
    loadStatus = {state: "starting", mapName, message: "Restarting the robot's software..."};
    waitUntilReady(mapName);  // runs in the background
}

// readiness check after loading a map, polled once per second until both pass:
// * ava (the robot's main control process) answers a status query - this is the same query the firmware's own watchdog scripts use (e.g. /usr/bin/restart_ava.sh), and it answers {"ret":"ok"} when idle and {"ret":"fail"} when busy (including while docked), but either answer means ava is up and processing commands
// * Valetudo is serving its API and reports the robot's status - Valetudo only knows the status once it's connected to the robot through miio, so this also covers miio having restarted
async function waitUntilReady(mapName) {
    const startTime = Date.now();
    while (Date.now() - startTime < READY_TIMEOUT_MS) {
        const [avaReady, valetudoReady] = await Promise.all([isAvaReady(), isValetudoReady()]);
        if (avaReady && valetudoReady) {
            console.log(`map ${mapName} loaded, robot ready after ${Math.round((Date.now() - startTime) / 1000)}s`);
            loadStatus = {state: "ready", mapName, message: "Robot is ready!"};
            child_process.execFile("aplay", ["-Dhw:0,0", path.join(path.dirname(process.execPath), "map-loaded.wav")], err => { if (err) { console.error("playing map loaded sound failed", err.message); } });  // play map loaded sound, which lives next to this executable
            return;
        }
        loadStatus.message = `Waiting for the robot to restart (${Math.round((Date.now() - startTime) / 1000)}s): robot software ${avaReady ? "ready" : "starting"}, Valetudo ${valetudoReady ? "ready" : "starting"}...`;
        await new Promise(resolve => setTimeout(resolve, 1000));
    }
    console.error(`map ${mapName} loaded, but robot did not become ready within ${READY_TIMEOUT_MS / 1000}s`);
    loadStatus = {state: "failed", mapName, message: `The map was loaded, but the robot didn't become ready within ${READY_TIMEOUT_MS / 60000} minutes. Check on the robot, and consider rebooting it.`};
}

function isAvaReady() {
    return new Promise(resolve => {
        child_process.execFile("avacmd", ["msg_cvt", JSON.stringify({type: "msgCvt", cmd: "status_idle"})], {timeout: 5000}, (err, stdout) => {
            resolve(!err && /"ret"\s*:\s*"(ok|fail)"/.test(stdout));
        });
    });
}

function isValetudoReady() {
    return new Promise(resolve => {
        const req = http.get({host: "127.0.0.1", port: VALETUDO_PORT, path: "/api/v2/robot/state/attributes"}, res => {
            let body = ""; res.on("data", chunk => body += chunk);
            res.on("end", () => resolve(res.statusCode === 200 && body.includes("StatusStateAttribute")));
        });
        req.setTimeout(5000, () => req.destroy());
        req.on("error", () => resolve(false));
    });
}

function saveMap(mapName) {
    if (!fs.existsSync(SAVE_PATH)) { fs.mkdirSync(SAVE_PATH, {recursive: true}); }
    const mapPath = path.join(SAVE_PATH, `${mapName}.tar.gz`);
    child_process.execSync(`tar -czf ${mapPath} -C / ${MAP_PATHS.map(p => `'${p}'`).join(" ")}`);
}
