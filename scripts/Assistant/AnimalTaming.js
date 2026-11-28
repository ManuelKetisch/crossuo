// CrossUO Animal Taming Trainer (ModernUO-kompatibel)
// Nutzt die verifizierte 4-Parameter-API Client.WalkTo(x, y, z, dist)
// Ablauf: Tier suchen -> Ranlaufen -> Zähmen & Folgen -> Umbenennen & Releasen -> Töten

const TARGETS = [
    // 0 - 50
    { name: "Chicken",         graphic: "0x00D0", min: 0,  max: 49 },
    { name: "Sheep",           graphic: "0x00CF", min: 11, max: 60 },
    { name: "Cow",             graphic: "0x00D8", min: 11, max: 60 },
    { name: "Cow (alt)",       graphic: "0x00E7", min: 11, max: 60 },
    { name: "Pig",             graphic: "0x00CB", min: 11, max: 60 },
    { name: "Goat",            graphic: "0x00D1", min: 11, max: 60 },
    // 30 - 80
    { name: "Hind",            graphic: "0x00ED", min: 23, max: 72 },
    { name: "Timber Wolf",     graphic: "0x00E1", min: 29, max: 78 },
    { name: "Black Bear",      graphic: "0x00D3", min: 35, max: 84 },
    { name: "Brown Bear",      graphic: "0x00A7", min: 41, max: 90 },
    { name: "Polar Bear",      graphic: "0x00D5", min: 35, max: 84 },
    // 50 - 105
    { name: "Great Hart",      graphic: "0x00EA", min: 59, max: 108 },
    { name: "Grizzly Bear",    graphic: "0x00D4", min: 59, max: 108 },
    { name: "Dire Wolf",       graphic: "0x0017", min: 83, max: 120 },
    { name: "Bull",            graphic: "0x00E8", min: 71, max: 120 },
    { name: "Bull (alt)",      graphic: "0x00E9", min: 71, max: 120 },
    { name: "Ridgeback",       graphic: "0x00BB", min: 83, max: 120 },
    // 90 - 120
    { name: "Frenzied Ostard", graphic: "0x00DA", min: 77, max: 120 },
    { name: "Unicorn",         graphic: "0x007A", min: 95, max: 120 },
    { name: "Drake",           graphic: "0x003C", min: 84, max: 120 },
    { name: "Dragon",          graphic: "0x003B", min: 93, max: 120 }
];

const SEARCH_RANGE = 18;
const START_TAME_RANGE = 4;    // Server-Startreichweite
const APPROACH_RANGE = 3;      // Läuft auf 3 Tiles ran (1 Tile Puffer gegen Weglaufen)
const FOLLOW_TAME_RANGE = 5;   // Nachziehen während des Zähmens
const PET_TEMP_NAME = "tamekill";
const KILL_MODE = "melee";     // "melee" oder "spell"
const KILL_SPELL = "Energy Bolt";

let lastPrintTime = 0;

function log(hue, msg) {
    // Schützt vor CrossUO Print-Throttling ("script print lines dropped")
    const now = Client.Now();
    if (now - lastPrintTime < 120) {
        Client.Wait(120);
    }
    Client.Print(hue, msg);
    lastPrintTime = Client.Now();
}

function readVal(obj, prop) {
    if (!obj) {
        return undefined;
    }
    const v = obj[prop];
    return typeof v === "function" ? v.call(obj) : v;
}

function getPlayerX() { return readVal(Player, "X"); }
function getPlayerY() { return readVal(Player, "Y"); }
function getPlayerZ() { return readVal(Player, "Z"); }

function getFollowers() {
    const f = readVal(Player, "Followers");
    return typeof f === "number" ? f : -1;
}

function getTamingSkill() {
    return Client.SkillValue("Animal Taming", "base");
}

function getDistance(serial, mob) {
    if (typeof Client.GetDistance === "function") {
        const d = Client.GetDistance(serial);
        if (typeof d === "number" && d >= 0 && d < 9999) {
            return d;
        }
    }
    const target = mob || Client.FindObject(serial);
    if (!target || !readVal(target, "Exists")) {
        return 9999;
    }
    const px = getPlayerX();
    const py = getPlayerY();
    const mx = readVal(target, "X");
    const my = readVal(target, "Y");
    if (typeof px === "number" && typeof mx === "number") {
        return Math.max(Math.abs(mx - px), Math.abs(my - py));
    }
    return 9999;
}

function stopWalkSafe() {
    if (typeof Client.StopWalking === "function") {
        try {
            Client.StopWalking();
        } catch (_) {}
    }
}

function walkToWithFallback(tx, ty, tz, dist) {
    if (Client.WalkTo(tx, ty, tz, dist)) {
        return true;
    }
    // Falls die exakte Zielkachel blockiert ist, Nachbarkacheln versuchen
    const offsets = [
        [1, 0], [-1, 0], [0, 1], [0, -1],
        [1, 1], [-1, -1], [1, -1], [-1, 1]
    ];
    for (let i = 0; i < offsets.length; i++) {
        if (Client.WalkTo(tx + offsets[i][0], ty + offsets[i][1], tz, dist)) {
            return true;
        }
    }
    return false;
}

function sideStepAvoid(mob) {
    const px = getPlayerX();
    const py = getPlayerY();
    const pz = getPlayerZ();
    const mx = readVal(mob, "X");
    const my = readVal(mob, "Y");
    if (typeof px !== "number" || typeof mx !== "number") {
        return;
    }

    const dx = mx > px ? 1 : (mx < px ? -1 : 0);
    const dy = my > py ? 1 : (my < py ? -1 : 0);

    // Seitlich (90 Grad) 2 Felder ausweichen, um Zäune/Bäume zu umlaufen
    const candidates = [
        [px - dy * 2, py + dx * 2],
        [px + dy * 2, py - dx * 2]
    ];
    for (let i = 0; i < candidates.length; i++) {
        if (Client.WalkTo(candidates[i][0], candidates[i][1], pz, 0)) {
            Client.Wait(700);
            return;
        }
    }
}

function walkToMob(serial, desiredDist, timeoutMs) {
    const deadline = Client.Now() + timeoutMs;
    let lastGoalX = -1;
    let lastGoalY = -1;
    let lastCmdTime = 0;
    let lastPX = getPlayerX();
    let lastPY = getPlayerY();
    let lastMoveTime = Client.Now();

    while (Client.Now() < deadline) {
        const mob = Client.FindObject(serial);
        if (!mob || !readVal(mob, "Exists") || readVal(mob, "Dead")) {
            stopWalkSafe();
            return false;
        }

        const dist = getDistance(serial, mob);
        if (dist <= desiredDist) {
            stopWalkSafe();
            return true;
        }

        const now = Client.Now();
        const px = getPlayerX();
        const py = getPlayerY();
        if (px !== lastPX || py !== lastPY) {
            lastPX = px;
            lastPY = py;
            lastMoveTime = now;
        }

        const mx = readVal(mob, "X");
        const my = readVal(mob, "Y");
        const mz = readVal(mob, "Z");

        // Wenn 2.5s keine Bewegung trotz Laufbefehl -> seitlich ausweichen
        if (now - lastMoveTime > 2500) {
            sideStepAvoid(mob);
            lastMoveTime = Client.Now();
            lastCmdTime = 0;
            continue;
        }

        // WalkTo nur neu anstoßen, wenn Ziel gewandert ist oder > 1000ms vergangen sind
        const mobMoved = (mx !== lastGoalX || my !== lastGoalY);
        if (mobMoved || (now - lastCmdTime >= 1000)) {
            walkToWithFallback(mx, my, mz, desiredDist);
            lastGoalX = mx;
            lastGoalY = my;
            lastCmdTime = now;
        }

        Client.Wait(250);
    }

    stopWalkSafe();
    const finalMob = Client.FindObject(serial);
    return finalMob && readVal(finalMob, "Exists") && getDistance(serial, finalMob) <= desiredDist;
}

function getActiveGumpId() {
    if (typeof Gumps.CurrentGump === "function") {
        const id = Gumps.CurrentGump();
        if (id && id !== 0) return id;
    }
    if (typeof Gumps.LastGump === "function") {
        const id = Gumps.LastGump();
        if (id && id !== 0) return id;
    }
    return 0;
}

function isOwnedPet(mob, followersBefore) {
    if (mob && readVal(mob, "CanChangeName")) {
        return true;
    }
    const nowFollowers = getFollowers();
    if (followersBefore >= 0 && nowFollowers > followersBefore) {
        return true;
    }
    return false;
}

function getEligibleGraphics(skill) {
    const graphics = [];
    for (let i = 0; i < TARGETS.length; i++) {
        const t = TARGETS[i];
        if (t.graphic && skill >= t.min && skill <= t.max) {
            graphics.push(t.graphic);
        }
    }
    return graphics;
}

function findNextTarget(skill) {
    const graphics = getEligibleGraphics(skill);
    if (graphics.length === 0) {
        return null;
    }

    const pattern = graphics.join("|");
    const found = Client.FindType(pattern, "0xFFFF", "ground", "mobile|live|ignoreself", SEARCH_RANGE);
    let best = null;
    let bestDist = 9999;

    for (let i = 0; i < found.length; i++) {
        const mob = Client.FindObject(found[i]);
        if (!mob || !readVal(mob, "Exists") || readVal(mob, "Dead") || readVal(mob, "Ignored")) {
            continue;
        }
        if (readVal(mob, "CanChangeName")) {
            continue;
        }
        const dist = getDistance(readVal(mob, "Serial"), mob);
        if (dist < bestDist) {
            bestDist = dist;
            best = mob;
        }
    }
    return best;
}

function tameMob(serial) {
    const followersBefore = getFollowers();

    for (let attempt = 0; attempt < 25; attempt++) {
        const mob = Client.FindObject(serial);
        if (!mob || !readVal(mob, "Exists") || readVal(mob, "Dead")) {
            stopWalkSafe();
            return "gone";
        }
        if (isOwnedPet(mob, followersBefore)) {
            stopWalkSafe();
            return "tamed";
        }

        // Auf APPROACH_RANGE (3 Tiles) heranlaufen -> sicher innerhalb START_TAME_RANGE (4)
        if (!walkToMob(serial, APPROACH_RANGE, 10000)) {
            if (getDistance(serial, mob) > START_TAME_RANGE) {
                log("0x0026", "Ziel nicht erreichbar (Dist " + getDistance(serial, mob) + ") - ignoriert.");
                return "ignore";
            }
        }

        Player.SetWarMode(false);
        Journal.Clear();
        Client.UseSkill("Animal Taming");
        if (!Client.WaitForTarget(2000)) {
            Client.Wait(800);
            continue;
        }

        // Kurz vor dem Target noch einmal prüfen, ob das Tier weggerannt ist
        const pre = Client.FindObject(serial);
        if (!pre || !readVal(pre, "Exists") || readVal(pre, "Dead")) {
            return "gone";
        }
        if (getDistance(serial, pre) > START_TAME_RANGE) {
            walkToMob(serial, APPROACH_RANGE, 3500);
        }

        Client.TargetObject(serial);

        // ModernUO: bis 6 Ticks x 3s = 18s -> 22s Puffer, aktiv nachziehen
        const end = Client.Now() + 22000;
        let result = "retry";
        let lastFollowX = -1;
        let lastFollowY = -1;
        let lastFollowTime = 0;

        while (Client.Now() < end) {
            const cur = Client.FindObject(serial);
            if (!cur || !readVal(cur, "Exists") || readVal(cur, "Dead")) {
                stopWalkSafe();
                return "gone";
            }

            if (Journal.Search("accept you as master") ||
                Journal.Search("wasn't even challenging") ||
                isOwnedPet(cur, followersBefore)) {
                stopWalkSafe();
                return "tamed";
            }

            if (Journal.Search("too many followers")) {
                stopWalkSafe();
                log("0x0026", "Follower-Limit voll! Bitte Pets releasen.");
                return "full";
            }

            if (Journal.Search("looks tame already")) {
                stopWalkSafe();
                return isOwnedPet(cur, followersBefore) ? "tamed" : "ignore";
            }

            if (Journal.Search("no chance of taming") ||
                Journal.Search("cannot be tamed") ||
                Journal.Search("too many owners") ||
                Journal.Search("must subdue") ||
                Journal.Search("already taming")) {
                stopWalkSafe();
                return "ignore";
            }

            if (Journal.Search("fail to tame") ||
                Journal.Search("anger the beast") ||
                Journal.Search("too far away") ||
                Journal.Search("clear path") ||
                Journal.Search("too angry")) {
                result = "retry";
                break;
            }

            const dist = getDistance(serial, cur);
            if (dist >= FOLLOW_TAME_RANGE) {
                const cx = readVal(cur, "X");
                const cy = readVal(cur, "Y");
                const cz = readVal(cur, "Z");
                const now = Client.Now();
                if (cx !== lastFollowX || cy !== lastFollowY || (now - lastFollowTime >= 1000)) {
                    walkToWithFallback(cx, cy, cz, APPROACH_RANGE);
                    lastFollowX = cx;
                    lastFollowY = cy;
                    lastFollowTime = now;
                }
            } else if (dist <= APPROACH_RANGE && lastFollowTime > 0) {
                stopWalkSafe();
                lastFollowTime = 0;
            }

            Client.Wait(250);
        }

        stopWalkSafe();
        if (result === "retry") {
            Client.Wait(600);
        }
    }
    return "ignore";
}

function tryRenamePet(serial, newName) {
    if (typeof Client.RenameMount !== "function") {
        return false;
    }
    try {
        Client.RenameMount(serial, newName);
    } catch (_) {
        return false;
    }

    const deadline = Client.Now() + 1200;
    while (Client.Now() < deadline) {
        const mob = Client.FindObject(serial);
        const name = readVal(mob, "Name");
        if (mob && readVal(mob, "Exists") && name && name.toLowerCase() === newName.toLowerCase()) {
            return true;
        }
        Client.Wait(150);
    }
    return false;
}

function releasePet(serial) {
    const followersBefore = getFollowers();
    let mob = Client.FindObject(serial);
    if (!mob || !readVal(mob, "Exists") || readVal(mob, "Dead")) {
        return true;
    }

    const renamed = tryRenamePet(serial, PET_TEMP_NAME);
    mob = Client.FindObject(serial);
    const petName = renamed ? PET_TEMP_NAME : (readVal(mob, "Name") || PET_TEMP_NAME);

    for (let attempt = 1; attempt <= 3; attempt++) {
        mob = Client.FindObject(serial);
        if (!mob || !readVal(mob, "Exists") || readVal(mob, "Dead")) {
            return true;
        }

        if (getDistance(serial, mob) > 6) {
            walkToMob(serial, 3, 3000);
        }

        Client.Say(petName + " release");

        let gumpOpened = false;
        try {
            if (typeof Gumps.WaitForGump === "function") {
                gumpOpened = Gumps.WaitForGump(0, 2000);
            } else {
                Client.Wait(600);
                gumpOpened = getActiveGumpId() !== 0;
            }
        } catch (_) {}

        if (gumpOpened) {
            const gumpId = getActiveGumpId();
            try {
                Gumps.SendAction(gumpId, 2);
            } catch (e) {
                log("0x0026", "Release-Gump Fehler: " + e);
            }
            Client.Wait(600);
        } else {
            Client.Wait(500);
        }

        const cur = Client.FindObject(serial);
        const followersNow = getFollowers();
        const followerDropped = followersBefore >= 0 && followersNow < followersBefore;
        const noLongerRenamable = cur && !readVal(cur, "CanChangeName");

        if (!cur || !readVal(cur, "Exists") || followerDropped || noLongerRenamable) {
            log("0x0044", "Pet released.");
            return true;
        }
    }

    log("0x0026", "Release fehlgeschlagen - Kill übersprungen.");
    return false;
}

function killMob(serial) {
    log("0x0058", "Töte Ziel...");
    const deadline = Client.Now() + 30000;
    let lastWalkTime = 0;
    let lastX = -1;
    let lastY = -1;

    Player.SetWarMode(true);
    Client.Attack(serial);

    while (Client.Now() < deadline) {
        const mob = Client.FindObject(serial);
        if (!mob || !readVal(mob, "Exists") || readVal(mob, "Dead")) {
            log("0x0044", "Ziel getötet.");
            break;
        }

        const dist = getDistance(serial, mob);
        const mx = readVal(mob, "X");
        const my = readVal(mob, "Y");
        const mz = readVal(mob, "Z");
        const now = Client.Now();

        if (KILL_MODE === "spell") {
            if (dist > 10 && (mx !== lastX || my !== lastY || now - lastWalkTime >= 1000)) {
                walkToWithFallback(mx, my, mz, 8);
                lastX = mx;
                lastY = my;
                lastWalkTime = now;
            }
            Client.CastTarget(KILL_SPELL, serial);
            Client.Wait(1800);
        } else {
            if (dist > 1 && (mx !== lastX || my !== lastY || now - lastWalkTime >= 800)) {
                walkToWithFallback(mx, my, mz, 1);
                lastX = mx;
                lastY = my;
                lastWalkTime = now;
            }
            Client.Attack(serial);
            Client.Wait(450);
        }
    }

    stopWalkSafe();
    Player.SetWarMode(false);
}

function main() {
    Client.IgnoreReset();
    log("0x0058", "Animal Taming Trainer gestartet.");
    let lastIdlePrint = 0;

    while (Client.Connected()) {
        try {
            const skill = getTamingSkill();
            const cap = Client.SkillValue("Animal Taming", "cap");
            if (cap > 0 && skill >= cap) {
                log("0x0044", "Animal Taming Cap erreicht (" + skill + ").");
                break;
            }

            const mob = findNextTarget(skill);
            if (!mob) {
                if (Client.Now() - lastIdlePrint > 10000) {
                    log("0x0035", "Kein passendes Tier in Reichweite (Skill " + skill + ")...");
                    lastIdlePrint = Client.Now();
                }
                Client.Wait(1000);
                continue;
            }

            const serial = readVal(mob, "Serial");
            const name = readVal(mob, "Name");
            log("0x0058", "Ziel: " + name + " (Dist " + getDistance(serial, mob) + ", Skill " + skill + ")");

            const outcome = tameMob(serial);
            if (outcome === "tamed") {
                if (releasePet(serial)) {
                    killMob(serial);
                }
                Client.Ignore(serial);
            } else if (outcome === "ignore") {
                Client.Ignore(serial);
            } else if (outcome === "full") {
                Client.Wait(3000);
            }
        } catch (err) {
            log("0x0026", "Script-Fehler: " + err);
            Client.Wait(1500);
        }

        Client.Wait(400);
    }
}

main();