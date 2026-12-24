"""Porter gap registry + CONVERT_NOTES rendering.

The registry (gaps.json, next to this file) is the heart of the
"improve FUSS via conversion" loop: every construct Porter cannot yet
convert is counted here, per app and in total. `porter.py gaps` ranks
them; the top of that list is the FUSS roadmap.
"""
import json
import os

HERE = os.path.dirname(os.path.abspath(__file__))
REGISTRY_PATH = os.path.join(HERE, "gaps.json")


class GapRegistry:
    def __init__(self, path=REGISTRY_PATH):
        self.path = path
        if os.path.exists(path):
            with open(path) as f:
                self.data = json.load(f)
        else:
            self.data = {"version": 1, "apps": {}, "constructs": {}}
        self.data.setdefault("apps", {})
        self.data.setdefault("constructs", {})

    def record(self, app, constructs, rules=None):
        """Record one app's construct counts. Idempotent per app: totals
        are recomputed from the per-app records, so re-running a
        conversion never double-counts. rules: {key: {fuss_feature, status}}."""
        rules = rules or {}
        clean = {k: int(v) for k, v in (constructs or {}).items() if int(v) > 0}
        self.data["apps"][app] = {"constructs": clean}
        totals = {}
        for app_name, app_rec in self.data["apps"].items():
            for key, count in app_rec.get("constructs", {}).items():
                t = totals.setdefault(key, {"count": 0, "apps": []})
                t["count"] += count
                if app_name not in t["apps"]:
                    t["apps"].append(app_name)
        for key, t in totals.items():
            rec = self.data["constructs"].setdefault(
                key, {"fuss_feature": "?", "status": "planned"})
            rec["count"] = t["count"]
            rec["apps"] = t["apps"]
            if key in rules:
                rec["fuss_feature"] = rules[key].get("fuss_feature", rec["fuss_feature"])
                rec["status"] = rules[key].get("status", rec["status"])

    def save(self):
        self.data["constructs"] = dict(
            sorted(self.data["constructs"].items(), key=lambda kv: -kv[1]["count"]))
        tmp = self.path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(self.data, f, indent=1, sort_keys=True)
            f.write("\n")
        os.replace(tmp, self.path)

    def ranked(self):
        return sorted(self.data["constructs"].items(), key=lambda kv: -kv[1]["count"])

    def render(self):
        lines = [f"{'construct':24s} {'count':>8s}  status          fuss feature"]
        for key, rec in self.ranked():
            lines.append(f"{key:24s} {rec['count']:8d}  {rec['status']:15s} {rec['fuss_feature']}")
        return "\n".join(lines)


def render_convert_notes(app, report, actions, converted, gaps_delta,
                         verification, registry=None):
    """Build the CONVERT_NOTES.md text for one conversion run."""
    out = [f"# Convert notes — {app}", ""]
    out.append(f"- Input: `{report['input']}` (kind: {report['input_kind']})")
    if report.get("sha256"):
        out.append(f"- SHA-256: `{report['sha256']}`")
    inv = report.get("inventory") or {}
    if inv:
        bits = [f"{k}={v}" for k, v in inv.items() if k != "by_extension"]
        if bits:
            out.append(f"- Inventory: {', '.join(bits)}")
    for n in report.get("notes", []):
        out.append(f"- Note: {n}")
    out += ["", "## Routes taken"]
    if actions:
        out += [f"- {a}" for a in actions]
    else:
        out += ["- (none executed — dry run or nothing applicable)"]
    out += ["", "## Converted"]
    out += [f"- {c}" for c in converted] or ["- (nothing)"]
    out += ["", "## Unsupported / gaps"]
    if gaps_delta:
        for key in sorted(gaps_delta, key=lambda k: -gaps_delta[k]):
            feat = "?"
            status = "planned"
            if registry and key in registry.data["constructs"]:
                rec = registry.data["constructs"][key]
                feat, status = rec["fuss_feature"], rec["status"]
            out.append(f"- `{key}`: {gaps_delta[key]}× -> {feat} [{status}]")
    else:
        out.append("- (none)")
    out += ["", "## Verification"]
    out += [f"- {v}" for v in verification] or ["- (none)"]
    out.append("")
    return "\n".join(out)
