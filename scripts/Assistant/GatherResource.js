// SPDX-License-Identifier: AGPL-3.0-or-later

const miningTools = [0x0F39, 0x0E85, 0x0E86];
const lumberAxes = new Set([
    0x0F43, 0x0F44, 0x0F45, 0x0F46, 0x0F47, 0x0F48, 0x0F49, 0x0F4A,
    0x0F4B, 0x0F4C, 0x13FA, 0x13FB, 0x1442, 0x1443, 0x08FD, 0x4068
]);

const miningResults = {
    prompt: 503033,
    empty: new Set([503040, 503042, 1044629]),
    miss: new Set([503043, 1044630]),
    success: new Set([
        1007072, 1007073, 1007074, 1007075, 1007076, 1007077, 1007078, 1007079, 1007080,
        1044606, 1044631
    ]),
    blocked: new Set([501862, 501863, 501864, 501865, 503041, 1010481, 1044632])
};
const lumberResults = {
    prompt: 1010018,
    empty: new Set([500493]),
    miss: new Set([500495]),
    success: new Set([500498, 1072540, 1072541, 1072542, 1072543, 1072544, 1072545, 1072546]),
    blocked: new Set([500487, 500489, 500497])
};
const blockedForBoth = new Set([500237, 500446, 1005213, 1019045, 1042001, 1061637, 1062334]);
const brokenTool = new Set([500499, 1044038]);
const pollInterval = 50;
const toolUseInterval = 1100;
const actionThrottled = 500119;
const cursorTimeout = 2500;
const harvestTimeout = 6500;

function findGatheringTool(mining, wornOut) {
    if (mining) {
        for (const graphic of miningTools) {
            const tool = Items.FindAllByID(graphic, -1, "backpack", true)
                .find(item => !wornOut.has(item.Serial));
            if (tool) {
                return tool.Serial;
            }
        }
    } else {
        for (const layer of [1, 2]) {
            const tool = Player.GetLayerItem(layer);
            if (tool && lumberAxes.has(tool.ItemID) && !wornOut.has(tool.Serial)) {
                return tool.Serial;
            }
        }
    }
    return 0;
}

function isDeepOreSeam(target) {
    const item = Items.FindBySerial(target.Serial);
    return item && item.Container === 0xFFFFFFFF && item.ItemID === 0x19B9 &&
        (item.Hue === 0x489 || item.Hue === 0x497);
}

function harvestOutcome(entry, rules, deepSeam) {
    const cliloc = entry.Cliloc();
    if (rules.empty.has(cliloc)) {
        return "empty";
    }
    if (brokenTool.has(cliloc)) {
        return "broken";
    }
    if (rules.blocked.has(cliloc) || blockedForBoth.has(cliloc)) {
        return "blocked";
    }
    if (rules.miss.has(cliloc)) {
        return "miss";
    }
    if (rules.success.has(cliloc)) {
        return "success";
    }
    // ModernUO uses plain system text for custom ore, logs, and deep ore seams.
    if (cliloc !== 0) {
        return null;
    }
    const text = entry.Text();
    if (rules === lumberResults) {
        return /^You cut some .+ logs\.$/.test(text) ? "success" : null;
    }
    if (deepSeam && text === "This seam is depleted. Check back later.") {
        return "empty";
    }
    if (deepSeam && /^(Stand beside the seam|You need \d+ Mining|Equip a usable mining tool)/.test(text)) {
        return "blocked";
    }
    if (/^You mine some .+ ore\.$/.test(text) ||
        (deepSeam && text.startsWith("You mine one portion of "))) {
        return "success";
    }
    return null;
}

function gatherResource(kind) {
    const mining = kind === "mining";
    const rules = mining ? miningResults : lumberResults;
    const wornOut = new Set();
    const missingTool = mining
        ? "You need a shovel or pickaxe in your backpack."
        : "Equip a lumberjacking axe.";
    const inform = text => Client.Print("0x03B2", text);

    if (Target.HasTarget()) {
        inform("Finish the current target before gathering.");
        return;
    }
    if (!findGatheringTool(mining, wornOut)) {
        inform(missingTool);
        return;
    }

    const map = Player.Map();
    const target = Target.PromptSelection(mining ? "Select a mining node." : "Select a tree.", 0x03B2, 30000);
    if (!target) {
        return;
    }
    const deepSeam = mining && !target.IsTile && isDeepOreSeam(target);
    if (!target.IsTile && !deepSeam) {
        inform(mining ? "Select mineable terrain or a deep ore seam." : "Select a tree in the world.");
        return;
    }

    let lastToolUse = null;
    let throttleRetries = 0;
    while (true) {
        if (lastToolUse !== null) {
            const remaining = toolUseInterval - ((Client.Now() - lastToolUse) >>> 0);
            if (remaining > 0) {
                Client.Wait(remaining);
            }
        }
        if (Player.Map() !== map || Player.Dead()) {
            return;
        }
        if (deepSeam && !isDeepOreSeam(target)) {
            return;
        }
        const tool = findGatheringTool(mining, wornOut);
        if (!tool) {
            inform(missingTool);
            return;
        }
        let marker = Client.LastJournalMessage()?.Sequence() ?? 0;
        if (Target.HasTarget() || !Items.UseItem(tool)) {
            return;
        }

        lastToolUse = Client.Now();
        let cursor = null;
        let promptSeen = false;
        let throttled = false;
        let outcome = null;
        do {
            for (const entry of Journal.GetEntriesAfter(marker, "sys|my")) {
                marker = entry.Sequence();
                promptSeen ||= entry.Cliloc() === rules.prompt;
                throttled ||= entry.Cliloc() === actionThrottled;
                const result = harvestOutcome(entry, rules, deepSeam);
                if (result === "broken" || result === "blocked") {
                    outcome = result;
                }
            }
            cursor = Target.GetGroundCursor();
            if (outcome || (promptSeen && cursor !== null)) {
                break;
            }
            Client.Wait(pollInterval);
        } while (((Client.Now() - lastToolUse) >>> 0) < cursorTimeout);

        if (outcome === "broken" && mining) {
            wornOut.add(tool);
            continue;
        }
        if (outcome) {
            return;
        }
        if (cursor === null || !promptSeen) {
            if (throttled && !Target.HasTarget() && throttleRetries < 2) {
                ++throttleRetries;
                continue;
            }
            inform("Gathering stopped. The tool did not open a target cursor.");
            return;
        }
        throttleRetries = 0;
        if (Player.Map() !== map || Player.Dead()) {
            return;
        }
        const sent = target.IsTile
            ? Target.TargetExecuteForCursor(cursor, target.X, target.Y, target.Z, target.Graphic)
            : Target.TargetExecuteForCursor(cursor, target.Serial);
        if (!sent) {
            return;
        }

        const harvestStart = Client.Now();
        do {
            for (const entry of Journal.GetEntriesAfter(marker, "sys|my")) {
                marker = entry.Sequence();
                const result = harvestOutcome(entry, rules, deepSeam);
                if (result === "empty" || result === "blocked") {
                    return;
                }
                if (result === "broken") {
                    if (!mining) {
                        return;
                    }
                    wornOut.add(tool);
                    outcome = "broken";
                } else if (!outcome) {
                    outcome = result;
                }
            }
            if (outcome) {
                break;
            }
            Client.Wait(pollInterval);
        } while (((Client.Now() - harvestStart) >>> 0) < harvestTimeout);

        if (!outcome) {
            inform("Gathering stopped. The shard did not confirm the attempt.");
            return;
        }
        // Let any tool-break message from the same harvest arrive before using
        // another tool, even when the shard returns the harvest result immediately.
        Client.Wait(150);
    }
}
