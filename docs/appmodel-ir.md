# AppModel IR — unified intermediate representation

Every extractor (static source parse, ELF scan, AT-SPI2 runtime dump,
LD_PRELOAD hooks, X11 trace, multi-size sampling) feeds ONE JSON model.
The Fuss backend (`MAIN.FAS` emission) reads only this model. Static
parsers remain as fallback extractors with lower confidence.

## Top level

```json
{
  "ir_version": 1,
  "app": {"name": "...", "id": "...", "version": "...", "source": "<deb|dir>"},
  "screens": [ Screen ],
  "connections": [ Connection ],
  "extractors_run": [{"name": "atspi|ldpreload|static-ui|static-c|elf|sampling|x11trace",
                      "status": "ok|failed|skipped", "detail": "..."}]
}
```

## Screen

```json
{
  "id": "mainwindow",
  "title": "qBittorrent",
  "kind": "window|dialog|sheet",
  "geometry": {"x":0,"y":0,"w":914,"h":563},
  "widgets": [ Widget ],          // flat, parent/children by id
  "provenance": {"extractor": "atspi", "source": "runtime tree walk"},
  "confidence": 0.98
}
```

## Widget

```json
{
  "id": "option_type_indicator_choice",
  "name": "option_type_indicator_choice",
  "role": "radio button|push button|check box|text|combo box|slider|label|frame|...",
  "kind": "radio|button|checkbox|entry|combo|spin|slider|label|box|canvas|togglebutton|progress",
  "text": "Indicator",
  "description": "...",
  "geometry": {"x":10,"y":40,"w":120,"h":18},
  "parent_id": "indicator_box",
  "children_ids": [],
  "state": {"sensitive": true, "checked": true, "focused": false, "enabled": true},
  "actions": ["click", "toggle"],
  "value": {"current": 0.0, "min": 0.0, "max": 100.0},
  "layout": {"expand_h": false, "expand_v": false, "fill": true, "weight_h": 0, "weight_v": 0},
  "provenance": {"extractor": "atspi", "source": "ATSPI tree: role=radio button path=/..."},
  "confidence": 0.95
}
```

Confidence scale: runtime-observed geometry/role 0.95–1.0; runtime
inferred (e.g. kind from role) 0.85–0.95; static source parse 0.6–0.85;
ELF-string heuristic 0.3–0.6; placeholder 0.1. Backend rule: a widget
below 0.90 confidence keeps the static/placeholder mapping instead of
the runtime one (per-widget, fields merged by confidence).

## Connection

```json
{"from_id": "...", "signal": "toggled", "to_id": "...", "slot": "setEnabled",
 "provenance": {"extractor": "ldpreload|static-ui"}, "confidence": 0.9}
```

## Merge rule

Extractors run in confidence order (atspi > ldpreload > sampling >
static-ui/static-c > elf). Field-level merge: higher-confidence
extractor wins per field (geometry, kind, text, state); structural
fields (parent/children) come from the highest-confidence extractor
that provides a complete tree for the screen.

## Backend emission

Since turn 75 parsers emit IR as their primary output: `parse_ui2`
and `x11_widgets_from_resources` return canonical AppModel IR widget
dicts (`_wd_to_ir`: kind/text/geometry, backend fields ga/ensrc/cmd
in `state`/`cmd`/`value`, provenance `static`, confidence 0.7), and
`build_pages` compiles them once through the backend adapter
(`_ir_to_wd`) for the Fuss template emitter. The internal layout
dict shape now exists only as scratch inside parsers. `--via-ir` /
`--no-via-ir` are retained for CLI compatibility (deprecated no-op;
emission is IR-primary unconditionally, proven byte-identical GW
arrays on greeter/Qt/XCalc). `--emit-ir` dumps the static IR JSON.
Runtime IR (`--ir model.json`, confidence ≥0.90) overrides
geometry/screen pages before emission; crawler screens replace
static pages when present; `--ir-only` builds pages solely from the
supplied IR.
