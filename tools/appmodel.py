"""AppModel IR: the unified intermediate representation every extractor
feeds and the Fuss backend reads. See docs/appmodel-ir.md for the schema.
"""
import copy

IR_VERSION = 1

# AT-SPI role name -> Fuss widget kind (from docs/fuss-api.md kinds)
ROLE_KIND = {
    "button": "button",
    "push button": "button",
    "push button menu": "button",
    "split button": "button",
    "link": "button",
    "filler": "box",
    "info bar": "box",
    "tearoff menu item": "button",
    "toggle button": "togglebutton",
    "check box": "checkbox",
    "radio button": "radio",
    "text": "entry",
    "password text": "entry",
    "combo box": "combo",
    "spin button": "spin",
    "slider": "slider",
    "progress bar": "progress",
    "label": "label",
    "heading": "label",
    "static": "label",
    "frame": "box",
    "panel": "box",
    "scroll pane": "box",
    "split pane": "box",
    "layered pane": "box",
    "fill": "box",
    "table": "box",
    "tree table": "box",
    "list": "box",
    "tree": "box",
    "icon": "box",
    "image": "box",
    "separator": "box",
    "drawing area": "canvas",
    "canvas": "canvas",
    "window": "box",
    "dialog": "box",
    "alert": "box",
    "menu": "box",
    "menu item": "button",
    "check menu item": "togglebutton",
    "radio menu item": "radio",
    "tear off menu item": "button",
    "toolbar": "box",
    "tool bar": "box",
    "status bar": "box",
    "page tab": "button",
    "page tab list": "box",
    "tab": "box",
    "tab panel": "box",
    "scroll bar": "slider",
    "file chooser": "box",
    "color chooser": "box",
    "font chooser": "box",
    "directory pane": "box",
    "application": "box",
    "desktop frame": "box",
    "internal frame": "box",
    "document frame": "box",
    "embedded": "box",
    "unknown": "box",
}


def new_model(app_name="", app_id="", version="", source=""):
    return {
        "ir_version": IR_VERSION,
        "app": {"name": app_name, "id": app_id, "version": version, "source": source},
        "screens": [],
        "connections": [],
        "extractors_run": [],
    }


def widget(wid, name="", role="", text="", geometry=None, parent_id=None,
           state=None, actions=None, value=None, layout=None,
           provenance=None, confidence=0.5, children_ids=None):
    return {
        "id": wid,
        "name": name or wid,
        "role": role,
        "kind": ROLE_KIND.get((role or "").lower(), "box"),
        "text": text or "",
        "description": "",
        "geometry": geometry or {"x": 0, "y": 0, "w": 0, "h": 0},
        "parent_id": parent_id,
        "children_ids": children_ids or [],
        "state": state or {},
        "actions": actions or [],
        "value": value,
        "layout": layout or {"expand_h": False, "expand_v": False,
                              "fill": True, "weight_h": 0, "weight_v": 0},
        "provenance": provenance or {"extractor": "unknown", "source": ""},
        "confidence": confidence,
    }


def merge_widget(dst, src):
    """Field-level merge: src wins where its confidence is higher."""
    for k, v in src.items():
        if k in ("id", "children_ids"):
            if v:
                dst[k] = v
            continue
        if k == "geometry":
            if src.get("confidence", 0) >= dst.get("confidence", 0) and any(v.values()):
                dst[k] = v
            continue
        if src.get("confidence", 0) >= dst.get("confidence", 0):
            dst[k] = copy.deepcopy(v)
    dst["confidence"] = max(dst.get("confidence", 0), src.get("confidence", 0))
    return dst


def add_extractor(model, name, status, detail=""):
    model["extractors_run"].append(
        {"name": name, "status": status, "detail": detail})
