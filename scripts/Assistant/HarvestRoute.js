// SPDX-License-Identifier: AGPL-3.0-or-later

function startHarvestRoute(lumber) {
    const command = lumber ? "LumberRoute" : "MineRoute";
    const label = lumber ? "Lumber route" : "Mining route";
    const waypoint = /^(\d+) (\d+) (\d+) (-?\d+) (\d+)\.$/;
    if (!Client.Connected() || Player.Dead() || Target.HasTarget()) {
        Client.Print("Finish the current target before starting a gathering route.");
        return;
    }

    const map = Player.Map();
    let marker = Client.LastJournalMessage()?.Sequence() ?? 0;
    const started = Client.Now();
    let lastPulse = started;
    let acknowledged = false;
    let walking = false;
    Client.Say("[" + command);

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
                if (text.startsWith(label + " stopped.")) {
                    return;
                }
                acknowledged ||= text.startsWith(label + ": select");
                if (text === label + ": halt.") {
                    stopWalking();
                    continue;
                }
                const prefix = label + ": walk ";
                const walk = text.startsWith(prefix) ? waypoint.exec(text.slice(prefix.length)) : null;
                if (walk) {
                    stopWalking();
                    const [, id, x, y, z, range] = walk.map(Number);
                    walking = PathFinding.PathFindTo(x, y, z, range);
                    if (!walking) {
                        Client.Say("[" + command + "Blocked " + id);
                    }
                }
            }

            const now = Client.Now();
            if (!acknowledged && ((now - started) >>> 0) >= 3500) {
                Client.Print("The shard did not start the " + label.toLowerCase() + ".");
                return;
            }
            if (acknowledged && ((now - lastPulse) >>> 0) >= 4000) {
                Client.Say("[" + command + "Pulse");
                lastPulse = now;
            }
            Client.Wait(100);
        }
    } finally {
        stopWalking();
    }
}
