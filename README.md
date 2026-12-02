# ProductionViewer -- StarRupture Plugin

A StarRupture plugin built on the StarRupture ModLoader that tracks every item your
factories produce and consume, and shows it in a live, searchable dashboard.

**Target:** Game client, plus a headless server build that feeds connected clients

**Requires:** ModLoader 1.24.0 or newer ([StarRupture-ModLoader](https://github.com/StarRupture-ModLoader/StarRupture-ModLoader))

On a dedicated server, keep the mod loader up to date. It carries the version object map rows for each server build. On a server build it has no rows for, counting and the split by base switch off.

---

## What It Does

ProductionViewer adds a "Production Viewer" panel (toggle with `P` by default) with
two columns: **Production** and **Consumption**. Each column shows:

- An overlaid graph with one line per item, all sharing a common scale so they're
  directly comparable.
- Axis labels showing the current max value, the start of the selected time range,
  and "now".
- A scrollable table per item: icon, name, sparkline history, running total, and
  rate per minute.

### Features

- **Time ranges** -- switch between 5s / 1m / 10m / 1h / All Time. All Time totals
  persist across sessions (see Persistence below).
- **Search/filter** -- type comma-separated terms to filter items by name in both
  columns; the graph above updates to match.
- **Hover to highlight** -- hovering a row in the table highlights that item's
  line in the graph above (and dims the rest), and hovering the graph itself shows
  a tooltip naming the nearest line.
- **Crafting coverage** -- production/consumption is tracked both for crafters near
  the player (actor-based hook) and for Mass-simulated factories far from the
  player (Mass ECS signal hook), so totals stay accurate across the whole base.
- **Icons** -- item icons are shown next to each item name. They come from the
  loader's image library, and a row whose icon is still loading keeps its place.
  Item pictures are drawn bigger and sharper than before.
  Ammo and the blueprint items are tracked as separate items, each with its own icon.
  The old combined row from an earlier version is removed from saved sessions, so these
  items count again from zero.
- **Game updates** -- the sizes of the base core query results, item stacks and the item name
  helper come from the loader's version map, so a game update that changes them
  no longer breaks tracking.

### Multiplayer

Only the server sees the whole base. A client's Mass simulation covers whatever
the engine has streamed in around that player, so tracking locally on a client
produces numbers that quietly disagree with what the factories are actually
doing. The server is therefore the sole authority:

- **Solo** -- tracks locally, exactly as before. Nothing is sent anywhere.
- **Dedicated server** (`Server Release` build, dropped into the server's
  `Plugins\` folder) -- tracks the whole base and pushes the results to every
  connected client. It has no UI of its own.
- **Client** -- tracks nothing and hooks nothing. The panel shows only what the
  server sent, with a status line saying how fresh it is. If the server has no
  ProductionViewer installed, the panel says so instead of showing a
  half-truth.

The feed is incremental. Items and base cores are announced once under a small
numeric id; after that only the amounts crafted since the previous update go
over the wire, and anything that produced nothing in an interval is simply left
out -- an idle base costs a packet header every five seconds and nothing more.
Item **All Time** totals are replicated as absolute values whenever a client
joins or re-syncs, so a player who connects halfway through a session still
sees the base's real lifetime figures rather than starting from zero.

Clients also receive each base core's world position, so distances and the
"Go" waypoint work for them the same as for the host.

### Go to a base

Click an item row to expand it: it lists the bases for that item. Each base with
a known position has a **Go** button. It opens a small overlay with an arrow and
the distance to that base.

With the **Go to Item** plugin installed and turned on (it is optional), Go on a
production row uses it instead, for the items it can track: it tracks the item in
Go to Item and points to that base, on the full map and on screen, and closes the
Go overlay if one is open. If Go to Item doesn't know where the item is produced
yet, its markers appear once it does. Hovering the button tells you when it uses
Go to Item, and after a click that failed, why (for example, you already track as
many items as Go to Item allows). Go on consumption rows, and on items Go to Item
can't track, opens the overlay as above and leaves what Go to Item tracks alone.

The Go overlay keeps showing the base's current name, and a rename shows within a few seconds. Its arrow turns with where the camera looks (in the drone), and a distance over 1000 m is shown in km. When a base core is demolished, its row in the breakdown stays but loses its distance within a few seconds, for clients on a server too, and the overlay closes. After you load a save or travel, the overlay finds the base again by its position. If it can't, it shows "Location lost." and closes after about a minute.

> **Listen hosts:** the ModLoader's network channel can only send to clients
> from a server build -- on a client build `SendPacketToAllClients` is a no-op.
> A listen host therefore still shows its *own* data correctly, but cannot feed
> anyone. The role handling already treats it as an authority, so it starts
> broadcasting for free if that ever changes.

#### Go to Item

With Go to Item, the Go button on a production row tracks that item and points you to the base you picked, on the full map and on screen. Hover the button to see what it will do, and why when it can't. Without Go to Item nothing is lost: Go opens the overlay and everything else works.

Needs Go to Item 0.1.0 or newer: [StarRupture-Plugin-GoToItem](https://github.com/StarRupture-ModLoader/StarRupture-Plugin-GoToItem).

### Persistence

"All Time" totals are written to the active save's per-plugin data folder and
reloaded automatically when a save is loaded, so long-run totals survive game
restarts. The shorter rolling windows (5s/1m/10m/1h) intentionally reset each
session.

### Configuration

Configurable via the ModLoader config UI / config file:

| Section | Key               | Default | Description                                                          |
|---------|-------------------|---------|----------------------------------------------------------------------|
| General | Enabled           | true    | Enable or disable the plugin                                          |
| Menu    | ToggleKey         | P       | Key to open / close the Production Viewer                             |
| Network | BroadcastInterval | 1.0     | Seconds between production updates sent from the server to clients    |
| Network | StaleAfterSeconds | 10.0    | Seconds without a server update before a client flags its data stale  |

---

## Installation

You can install and update ProductionViewer from the mod loader's Browse list. To install by hand instead, build it as described below.

---

## Building

Put the plugin next to `StarRupture-Plugin-SDK` and `StarRupture-Game-SDK`:

```
git clone https://github.com/StarRupture-ModLoader/StarRupture-Game-SDK.git
git clone https://github.com/StarRupture-ModLoader/StarRupture-Plugin-SDK.git
git clone https://github.com/StarRupture-ModLoader/StarRupture-Plugin-ProductionViewer.git
```

```
<parent folder>/
├── StarRupture-Game-SDK/
├── StarRupture-Plugin-SDK/
└── StarRupture-Plugin-ProductionViewer/
```

To build against other folders, pass `/p:PluginSDKInclude=...` and `/p:GameSDKRoot=...` to msbuild.

Then:

1. Open `StarRupture-Plugin-ProductionViewer.sln` in Visual Studio 2022
2. Build the `Client Release` configuration (x64)
3. The output DLL is written to `build\Client Release\Plugins\ProductionViewer.dll`
4. Drop it into `Binaries\Win64\Plugins\` alongside `dwmapi.dll` and launch the game

For dedicated servers, build `Server Release` instead and drop
`build\Server Release\Plugins\ProductionViewer.dll` into the server's
`Plugins\` folder. The ModLoader refuses a DLL whose build target doesn't match
its own, so the two are not interchangeable — and both ends must be on the same
plugin version, or the packet schema check drops the feed and clients fall back
to "waiting for the server".

See [PluginDevelopment.md](PluginDevelopment.md) for the full plugin API reference.

## Reporting Bugs

Found a bug? [Report it on GitHub](https://github.com/StarRupture-ModLoader/StarRupture-Plugin-ProductionViewer/issues) and attach your `ModLoader.log` (in `<game>\StarRupture\Binaries\Win64\ModLoader\Logs\`).

## Credits

Original mod by [@AlienXAXS](https://github.com/AlienXAXS).

Maintained by [@msantoro12](https://github.com/msantoro12).
