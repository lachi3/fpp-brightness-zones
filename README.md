# fpp-brightness-zones

Real-time brightness for separate zones of an FPP display, each with its own level
and fades, plus a Master level that scales everything. Based on
[fpp-brightness](https://github.com/FalconChristmas/fpp-brightness) by Daniel Kulp
(GPL-3.0), and works the same way: every output frame, just before the data goes to
the controllers, each channel's value is passed through a 256-entry lookup table.
This plugin keeps one table per zone.

```
channel in zone Z    -> value x Master% x Z%
  (Follows Master off) -> value x Z%
channel in no zone   -> value x Master%
excluded channel     -> left alone
```

Levels run 0-200 (100 = as sequenced), like the original.

## Zones

Set up on the plugin page (Status/Control > Brightness Zones). Each zone has a name
and is defined by channel ranges (1-based, e.g. `1-512,1000`), by Pixel Overlay
Model names (with `*` and `?` wildcards, e.g. `Roof*, Mega Tree`), or both.

If a channel is in more than one zone, **the zone lower in the list wins**. A broad
zone such as "Whole Yard" can go first and smaller zones below it override parts
of it. The page shows how many channels each zone actually controls, and
highlights a zone that is completely covered by others.

Each zone has a **Follows Master** setting, on by default. Turn it off and the zone
ignores Master entirely and uses only its own level, e.g. a sign or a flood that
should stay at full while the rest of the show is dimmed.

Excluded channels and models (for moving head pan and tilt and similar) are never
dimmed, whatever zone they fall in.

Model names are looked up in this FPP's `model-overlays.json` when fppd starts and
when the zones are saved. After changing the layout in xLights, upload Models again
and press Save Zones. Zone names cannot contain `/ , * ?`, and `Master` is reserved.

## Control

| Way | Example |
| --- | --- |
| FPP command | `Zone Brightness` (zone, 0-200), `Zone Brightness Adjust` (zone, -200..200), `Zone Brightness Fade` (zone, level, seconds) |
| REST | `GET /api/plugin-apis/BrightnessZones/Roof/60` |
| | `GET /api/plugin-apis/BrightnessZones/Roof/Fade/0/5` (fade to 0 over 5 s) |
| | `GET /api/plugin-apis/BrightnessZones/Roof/Adjust/-10` |
| | `GET /api/plugin-apis/BrightnessZones/Roof` (current level) |
| | `GET /api/plugin-apis/BrightnessZones` (everything, JSON) |
| MQTT | `{FPP topic}/BrightnessZones/Roof` payload `60`, `ON`, `OFF`, or `0,5` to fade |

Anywhere a zone is asked for you can also use `Master`, or a wildcard (`Yard*`)
to change every matching zone at once. A blank zone means Master. In REST, encode
spaces in zone names as `%20`.

Zone definitions can also be read and written as JSON at
`/api/plugin-apis/BrightnessZonesConfig` (GET, or POST the same shape back):

```json
{
  "zones": [
    { "name": "Roof", "ranges": "", "models": "Roof*" },
    { "name": "Mega Tree", "ranges": "", "models": "MegaTree" },
    { "name": "Porch", "ranges": "20001-20600", "models": "", "followMaster": false }
  ],
  "excludeRanges": "",
  "excludeModels": "MovingHead*"
}
```

`followMaster` can be left out; it defaults to `true`.

## MultiSync

When MultiSync is on, level changes on the player are sent to remotes running this
plugin and applied to zones **with the same name**. Each remote keeps its own zone
definitions, so the same zone name can cover different channels on each one.

## Saved state

- `config/plugin.fpp-brightness-zones.json`: zone definitions.
- `config/plugin.fpp-brightness-zones-levels.json`: last levels. A fade is saved
  at its end value, so a restart mid-fade comes back where the fade was heading.

## With the original plugin

The two can be installed together, but both apply their brightness, so they
multiply. Either uninstall fpp-brightness or leave it at 100. The command names,
API paths and MQTT topic are different, so nothing clashes.

## Install

Needs FPP 10 or later (it uses FPP's plugin API registration and output range
snapshot, which the original's current version also needs).

In FPP, go to Content Setup > Plugin Manager, paste this into the box at the top,
and install:

```
https://raw.githubusercontent.com/lachi3/fpp-brightness-zones/master/pluginInfo.json
```

Or by hand on the FPP: copy the folder to `/home/fpp/media/plugins/fpp-brightness-zones`,
run `make SRCDIR=/opt/fpp/src` in it, and restart fppd.
