// SPDX-License-Identifier: AGPL-3.0-or-later

(() => {
    if (!Client.Connected() || Player.Dead() || Target.HasTarget()) {
        Client.Print("Finish the current target before starting a mining route.");
        return;
    }

    const map = Player.Map();
    let marker = Client.LastJournalMessage()?.Sequence() ?? 0;
    const started = Client.Now();
    let lastPulse = started;
    let acknowledged = false;
    let walking = false;
    Client.Say("[MineRoute");

    function stopWalking() {
        if (walking) {
            PathFinding.Stop();
            walking = false;
        }
    }

    try {
        while (Client.Connected() && !Player.Dead() && Player.Map() === map) {
            for (const entry of Journal.GetEntriesAfter(marker, "sys|my")) {
                marker = entry.Sequence();
                // Unicode system packets can leave their terminator in the Assist journal.
                const text = entry.Text().replace(/[\0\s]+$/, "");
                if (text.startsWith("Mining route stopped.")) {
                    return;
                }
                acknowledged ||= text.startsWith("Mining route: select");
                if (text === "Mining route: halt.") {
                    stopWalking();
                    continue;
                }
                const walk = /^Mining route: walk (\d+) (\d+) (\d+) (-?\d+) (\d+)\.$/.exec(text);
                if (walk) {
                    stopWalking();
                    const [, id, x, y, z, range] = walk.map(Number);
                    walking = PathFinding.PathFindTo(x, y, z, range);
                    if (!walking) {
                        Client.Say("[MineRouteBlocked " + id);
                    }
                }
            }

            const now = Client.Now();
            if (!acknowledged && ((now - started) >>> 0) >= 3500) {
                Client.Print("The shard did not start a mining route.");
                return;
            }
            if (acknowledged && ((now - lastPulse) >>> 0) >= 4000) {
                Client.Say("[MineRoutePulse");
                lastPulse = now;
            }
            Client.Wait(100);
        }
    } finally {
        stopWalking();
    }
})();
