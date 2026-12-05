#!/usr/bin/env python3
"""store-export - Export the Am-Droid App Store as static files for GitHub Pages / web hosts.

Generates a static web directory ready to be served by GitHub Pages, Cloudflare, S3, or any HTTP server:
  - catalog          The raw text catalog (STORE1 ... @END) fetched by the App Store
  - pkg/<ID>         The package binary for each app (e.g. pkg/HELLO, pkg/SNAKE)
  - pkg/<ID>.ADP     Copy with extension for direct browser downloads
  - index.html       A modern, dark-mode web showcase of the App Store
  - .nojekyll        Disables Jekyll processing on GitHub Pages

Usage:
  python3 tools/store-export.py [--apps examples/apps] [--out out/store-static]
"""
import argparse
import html
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read_kv(path):
    out = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\r\n")
            if "=" in line and not line.startswith("#"):
                k, v = line.split("=", 1)
                out[k.strip()] = v.strip()
    return out


def build_package(appdir, out_path):
    cmd = [sys.executable, os.path.join(ROOT, "tools", "adp-build.py"), appdir, "-o", out_path]
    subprocess.run(cmd, check=True)


def export_store(appsdir, outdir):
    os.makedirs(outdir, exist_ok=True)
    pkg_dir = os.path.join(outdir, "pkg")
    os.makedirs(pkg_dir, exist_ok=True)

    apps = []
    for d in sorted(os.listdir(appsdir)):
        p = os.path.join(appsdir, d)
        if not os.path.isdir(p):
            continue
        manifest_path = os.path.join(p, "app.manifest")
        meta_path = os.path.join(p, "store.meta")
        if not os.path.exists(manifest_path) or not os.path.exists(meta_path):
            continue

        man = read_kv(manifest_path)
        meta = read_kv(meta_path)
        app_id = man.get("id", d).upper()

        # Build ADP package
        adp_target = os.path.join(pkg_dir, f"{app_id}.ADP")
        build_package(p, adp_target)
        # Also create file without extension so 'GET /pkg/<ID>' works on static hosts
        raw_target = os.path.join(pkg_dir, app_id)
        shutil.copyfile(adp_target, raw_target)

        entry = dict(man)
        entry.update(meta)
        entry["id"] = app_id
        entry["size"] = str(os.path.getsize(adp_target))
        art = os.path.join(p, "ICON")
        if os.path.exists(art):
            with open(art, encoding="ascii") as f:
                entry["art"] = ";".join(l.strip() for l in f if l.strip())
        apps.append(entry)

    # Sort: featured first, then alphabetical by name
    apps.sort(key=lambda e: (e.get("featured") != "1", e.get("name", "").lower()))

    # 1. Write the Am-Droid catalog file (raw protocol)
    cat_lines = ["STORE1"]
    for e in apps:
        cat_lines.append("@" + e["id"])
        for k in ("name", "version", "author", "icon", "desc", "perms", "requires", "category",
                  "color", "tagline", "about", "featured", "size", "art"):
            if k in e:
                cat_lines.append(f"{k}={e[k].replace(chr(10), ' ')}")
    cat_lines.append("@END")
    catalog_content = "\n".join(cat_lines) + "\n"

    with open(os.path.join(outdir, "catalog"), "w", encoding="utf-8") as f:
        f.write(catalog_content)

    # 2. Write .nojekyll for GitHub Pages
    with open(os.path.join(outdir, ".nojekyll"), "w") as f:
        pass

    # 3. Write modern web index.html
    html_cards = []
    for a in apps:
        name = html.escape(a.get("name", a["id"]))
        cat = html.escape(a.get("category", "App"))
        tagline = html.escape(a.get("tagline", a.get("desc", "")))
        about = html.escape(a.get("about", ""))
        ver = html.escape(a.get("version", "1.0"))
        author = html.escape(a.get("author", "Am-Droid"))
        color = a.get("color", "3DDC97")
        size_kb = int(a.get("size", 0)) / 1024
        app_id = a["id"]
        featured_badge = '<span class="badge featured">Featured</span>' if a.get("featured") == "1" else ""

        html_cards.append(f"""
        <div class="card" style="--accent: #{color}">
            <div class="card-header">
                <div class="icon-box" style="background: #{color}22; border-color: #{color}66; color: #{color}">
                    <span>{name[0]}</span>
                </div>
                <div class="title-box">
                    <div class="name-row">
                        <h3>{name}</h3>
                        {featured_badge}
                    </div>
                    <p class="tagline">{tagline}</p>
                </div>
            </div>
            <p class="about">{about}</p>
            <div class="card-footer">
                <div class="meta">
                    <span class="category">{cat}</span>
                    <span class="dot">•</span>
                    <span>v{ver}</span>
                    <span class="dot">•</span>
                    <span>{size_kb:.1f} KB</span>
                </div>
                <a href="pkg/{app_id}.ADP" class="btn-dl" download>Download .ADP</a>
            </div>
        </div>
        """)

    index_html = f"""<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <title>Am-Droid App Store</title>
    <link rel="preconnect" href="https://fonts.googleapis.com">
    <link href="https://fonts.googleapis.com/css2?family=Space+Grotesk:wght@400;600;700&family=JetBrains+Mono:wght@400;600&display=swap" rel="stylesheet">
    <style>
        :root {{
            --bg: #0B1015;
            --surf: #131A21;
            --card: #1B242D;
            --border: #2A3642;
            --text: #F0F4F8;
            --muted: #8E9BA8;
            --accent: #5A8CF0;
            --brand: #3DDC97;
        }}
        * {{ box-sizing: border-box; margin: 0; padding: 0; }}
        body {{
            background: var(--bg);
            color: var(--text);
            font-family: 'Space Grotesk', -apple-system, sans-serif;
            padding: 32px 16px;
            display: flex;
            justify-content: center;
        }}
        .container {{
            max-width: 960px;
            width: 100%;
        }}
        header {{
            margin-bottom: 36px;
            display: flex;
            flex-direction: column;
            gap: 12px;
        }}
        .brand-badge {{
            display: inline-flex;
            align-items: center;
            gap: 8px;
            background: rgba(90, 140, 240, 0.12);
            border: 1px solid rgba(90, 140, 240, 0.3);
            color: var(--accent);
            padding: 6px 14px;
            border-radius: 999px;
            font-size: 13px;
            font-weight: 600;
            width: fit-content;
        }}
        h1 {{
            font-size: 38px;
            font-weight: 700;
            letter-spacing: -0.5px;
        }}
        .subtitle {{
            color: var(--muted);
            font-size: 17px;
            max-width: 640px;
            line-height: 1.5;
        }}
        .setup-box {{
            background: var(--surf);
            border: 1px solid var(--border);
            border-radius: 14px;
            padding: 20px;
            margin-bottom: 40px;
        }}
        .setup-box h2 {{
            font-size: 16px;
            margin-bottom: 8px;
            color: var(--brand);
            display: flex;
            align-items: center;
            gap: 8px;
        }}
        .setup-box code {{
            display: block;
            background: #090C10;
            padding: 10px 14px;
            border-radius: 8px;
            font-family: 'JetBrains Mono', monospace;
            font-size: 14px;
            color: #A9B7C6;
            overflow-x: auto;
            margin-top: 8px;
        }}
        .grid {{
            display: grid;
            grid-template-columns: repeat(auto-fill, minmax(290px, 1fr));
            gap: 20px;
        }}
        .card {{
            background: var(--card);
            border: 1px solid var(--border);
            border-radius: 16px;
            padding: 20px;
            display: flex;
            flex-direction: column;
            transition: transform 0.15s, border-color 0.15s;
        }}
        .card:hover {{
            transform: translateY(-2px);
            border-color: var(--accent);
        }}
        .card-header {{
            display: flex;
            gap: 14px;
            align-items: center;
            margin-bottom: 12px;
        }}
        .icon-box {{
            width: 48px;
            height: 48px;
            border-radius: 12px;
            border: 1px solid;
            display: flex;
            align-items: center;
            justify-content: center;
            font-size: 20px;
            font-weight: 700;
            flex-shrink: 0;
        }}
        .name-row {{
            display: flex;
            align-items: center;
            gap: 8px;
        }}
        .name-row h3 {{
            font-size: 18px;
            font-weight: 700;
        }}
        .badge.featured {{
            background: rgba(61, 220, 151, 0.15);
            color: var(--brand);
            border: 1px solid rgba(61, 220, 151, 0.4);
            font-size: 10px;
            font-weight: 600;
            text-transform: uppercase;
            padding: 2px 6px;
            border-radius: 6px;
        }}
        .tagline {{
            font-size: 13px;
            color: var(--muted);
        }}
        .about {{
            font-size: 14px;
            color: #C0C8D0;
            line-height: 1.45;
            margin-bottom: 20px;
            flex-grow: 1;
        }}
        .card-footer {{
            display: flex;
            justify-content: space-between;
            align-items: center;
            padding-top: 14px;
            border-top: 1px solid rgba(255, 255, 255, 0.06);
        }}
        .meta {{
            font-size: 12px;
            color: var(--muted);
            display: flex;
            align-items: center;
            gap: 6px;
        }}
        .btn-dl {{
            background: #253342;
            color: #E2ECF8;
            padding: 6px 12px;
            border-radius: 8px;
            text-decoration: none;
            font-size: 13px;
            font-weight: 600;
            transition: background 0.15s;
        }}
        .btn-dl:hover {{
            background: var(--accent);
            color: #FFF;
        }}
    </style>
</head>
<body>
    <div class="container">
        <header>
            <div class="brand-badge">⚡ Am-Droid OS Ecosystem</div>
            <h1>App Store Online Catalog</h1>
            <p class="subtitle">Official static repository of packages for Am-Droid OS. Discover, install, and update apps directly from the Am-Droid Desktop or Phone shell.</p>
        </header>

        <div class="setup-box">
            <h2>Connect Am-Droid OS to this Repository</h2>
            <p style="font-size: 14px; color: var(--muted);">To point your Am-Droid system to this repository, write your host into <code>STORE.CFG</code> on the FAT32 disk root:</p>
            <code>echo "YOUR_DOMAIN_OR_IP" > STORE.CFG</code>
        </div>

        <div class="grid">
            {''.join(html_cards)}
        </div>
    </div>
</body>
</html>
"""
    with open(os.path.join(outdir, "index.html"), "w", encoding="utf-8") as f:
        f.write(index_html)

    print(f"Exported {len(apps)} app(s) to '{outdir}':")
    for a in apps:
        print(f"  - {a['id']:<10} {a.get('name', ''):<20} ({a.get('category', ''):<12} {int(a.get('size', 0))/1024:.1f} KB)")
    print(f"Generated catalog and index.html in '{outdir}'.")


def main():
    ap = argparse.ArgumentParser(description="Export Am-Droid App Store static files")
    ap.add_argument("--apps", default=os.path.join(ROOT, "examples", "apps"), help="apps directory")
    ap.add_argument("--out", default=os.path.join(ROOT, "out", "store-static"), help="output static directory")
    args = ap.parse_args()
    export_store(args.apps, args.out)


if __name__ == "__main__":
    main()
