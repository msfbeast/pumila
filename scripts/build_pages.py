"""Package Pumila for GitHub Pages with static links to the published source revision."""

from html import escape
import os
from pathlib import Path
import re
import shutil
from urllib.parse import urlsplit


ROOT = Path(__file__).resolve().parents[1]
ASSETS = ("board.svg", "demo.mp4", "desktop.jpg", "family.svg", "mark.svg", "style.css")


def build(out: Path, url: str, repository: str, sha: str) -> None:
    parsed = urlsplit(url)
    if parsed.scheme != "https" or not parsed.hostname or parsed.query or parsed.fragment:
        raise ValueError("Expected HTTPS Pages base URL")
    if not re.fullmatch(r"[\w.-]+/[\w.-]+", repository) or not re.fullmatch(r"[0-9a-f]{40}", sha):
        raise ValueError("Invalid GitHub repository or revision")
    source = ROOT / "site"
    html = (source / "index.html").read_text(encoding="utf-8")
    repo = f"https://github.com/{repository}"

    def link(match: re.Match) -> str:
        file = match[1]
        if file and (".." in Path(file).parts or not (ROOT / file).is_file()):
            raise ValueError(f"Unknown document: {file}")
        target = f"{repo}/blob/{sha}/{file}" if file else repo
        return f'href="{target}"'

    html = re.sub(r'data-file="([\w./-]*)" href="[^"]+"', link, html)
    if "data-file=" in html or 'href="../' in html:
        raise ValueError("Unresolved local source link")
    base = escape(url.rstrip("/")) + "/"
    title = html.split("<title>")[1].split("</title>")[0]
    description = html.split('<meta name="description" content="')[1].split('"')[0]
    metadata = f"""<link rel="canonical" href="{base}">
<meta property="og:type" content="website">
<meta property="og:title" content="{title}">
<meta property="og:description" content="{description}">
<meta property="og:url" content="{base}">
<meta property="og:image" content="{base}desktop.jpg">
<meta property="og:image:alt" content="The macOS desktop on the Raspberry Pi 3 display">
<meta name="twitter:card" content="summary_large_image">"""
    out.mkdir(parents=True, exist_ok=False)
    for asset in ASSETS:
        shutil.copyfile(source / asset, out / asset)
    (out / "index.html").write_text(html.replace("</head>", metadata + "\n</head>"), encoding="utf-8")


if __name__ == "__main__":
    build(ROOT / "build/pages", os.environ["SITE_URL"], os.environ["GITHUB_REPOSITORY"], os.environ["GITHUB_SHA"])
