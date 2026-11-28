function diagnoseMovement() {
    Client.Print("0x0058", "=== CrossUO Movement Diagnose ===");

    const getCoord = (key) => {
        const v = Player[key];
        return typeof v === "function" ? v.call(Player) : v;
    };

    try {
        Client.Print("0x0058", "typeof Player.X = " + typeof Player.X);
        Client.Print("0x0058", "Start-Pos: " + getCoord("X") + ", " + getCoord("Y") + ", " + getCoord("Z"));
    } catch (e) {
        Client.Print("0x0026", "Player-Pos Fehler: " + e);
        return;
    }

    const apiNames = [
        "WalkTo", "StopWalking", "Follow", "Step", "Walk", "Run",
        "Move", "Pathfind", "IsWalking", "Walking", "Turn", "GetDistance"
    ];

    const clientApis = [];
    const playerApis = [];
    for (let i = 0; i < apiNames.length; i++) {
        const n = apiNames[i];
        if (typeof Client[n] !== "undefined") clientApis.push(n + ":" + typeof Client[n]);
        if (typeof Player[n] !== "undefined") playerApis.push(n + ":" + typeof Player[n]);
    }
    Client.Print("0x0058", "Client: " + (clientApis.join(", ") || "keine"));
    Client.Print("0x0058", "Player: " + (playerApis.join(", ") || "keine"));

    const sx = getCoord("X");
    const sy = getCoord("Y");
    const sz = getCoord("Z");

    if (typeof Client.WalkTo === "function") {
        try {
            Client.Print("0x0035", "Test 1: Client.WalkTo(x+3, y, z, 0)...");
            const r1 = Client.WalkTo(sx + 3, sy, sz, 0);
            Client.Wait(2000);
            Client.Print("0x0044", "Nach Test 1 (ret=" + r1 + "): " + getCoord("X") + ", " + getCoord("Y"));
        } catch (e) {
            Client.Print("0x0026", "Test 1 Fehler: " + e);
        }
    }

    if (getCoord("X") === sx && getCoord("Y") === sy && typeof Client.Step === "function") {
        try {
            Client.Print("0x0035", "Test 2: Client.Step(2, true)...");
            Client.Step(2, true);
            Client.Wait(300);
            Client.Step(2, true);
            Client.Wait(500);
            Client.Print("0x0044", "Nach Test 2: " + getCoord("X") + ", " + getCoord("Y"));
        } catch (e) {
            Client.Print("0x0026", "Test 2 Fehler: " + e);
        }
    }

    if (getCoord("X") === sx && getCoord("Y") === sy && typeof Client.Walk === "function") {
        try {
            Client.Print("0x0035", "Test 3: Client.Walk('East')...");
            Client.Walk("East");
            Client.Wait(300);
            Client.Walk("East");
            Client.Wait(500);
            Client.Print("0x0044", "Nach Test 3: " + getCoord("X") + ", " + getCoord("Y"));
        } catch (e) {
            Client.Print("0x0026", "Test 3 Fehler: " + e);
        }
    }
}

diagnoseMovement();