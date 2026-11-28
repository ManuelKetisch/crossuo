// SPDX-License-Identifier: AGPL-3.0-or-later

function smeltBackpack() {
    if (Target.HasTarget()) {
        Client.Print("0x03B2", "Finish the current target before smelting.");
        return;
    }

    let marker = Client.LastJournalMessage()?.Sequence() ?? 0;
    Client.Say("[SmeltBackpack");
    const requested = Client.Now();
    let acknowledged = false;
    while (Client.Connected()) {
        for (const entry of Journal.GetEntriesAfter(marker, "sys|my")) {
            marker = entry.Sequence();
            const text = entry.Text();
            acknowledged ||= text.startsWith("Select a forge to smelt your backpack ore.") ||
                text.startsWith("Smelting backpack ore.");
            if (text.startsWith("Smelting finished.") || text.startsWith("Smelting stopped.")) {
                return;
            }
        }
        if (!acknowledged && ((Client.Now() - requested) >>> 0) >= 2500) {
            Client.Print("0x03B2", "The shard did not start backpack smelting.");
            return;
        }
        Client.Wait(150);
    }
}

smeltBackpack();
