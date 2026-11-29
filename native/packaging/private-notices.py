"""LICENCE.txt and THIRD_PARTY_NOTICES.md of a private Linux or macOS edition.

usage: python3 private-notices.py <native/packaging> <destination folder> <private tools folder>

As make-release.ps1 writes them for the Windows private build: the parts of
the notices marked <!-- public-edition --> are left out, a list of the tools
this edition carries is added, and the licence's "no Sony software" sentence
says that the tools folder carries other parties' tools.
"""
import os
import re
import sys


def main(src, dest, tools):
    notices = open(os.path.join(src, "THIRD_PARTY_NOTICES-native.md"), encoding="utf-8").read().replace("\r", "")
    if "<!-- public-edition" not in notices:
        sys.exit("THIRD_PARTY_NOTICES-native.md has no <!-- public-edition --> part")
    notices = re.sub(r"(?s)<!-- public-edition[^>]*-->\n.*?<!-- /public-edition -->\n", "", notices)
    has = lambda name: os.path.isdir(os.path.join(tools, name))
    rows = []
    if has("fpkg-toolkit"):
        rows.append("| `tools/fpkg-toolkit` | Sony Interactive Entertainment's PS5 Publishing Tools (`prospero-pub-cmd.exe` and its files), the builder's own copy, run through Wine | Sony's software. It is not part of this program and not covered by its licence |")
    if has("fpkg-cli"):
        rows.append("| `tools/fpkg-cli` | fpkg-cli from PSVIETHOA FPKG Builder (https://github.com/thanhsondev/PSVIETHOA-FPKG-Builder), the front end of drakmor's LibProsperoPkg (https://github.com/drakmor/LibProsperoPkg), this system's build | Their authors' terms (see those addresses). Not part of this program and not covered by its licence |")
    if has("youtube"):
        rows.append("| `tools/youtube` | YouTube app packages (.pkg), the builder's own copies, for the Y2JB tab | Their owners' software. Not part of this program and not covered by its licence |")
    if has("wine"):
        rows.append("| `tools/wine` | Wine (https://www.winehq.org/), as shipped inside PSVIETHOA FPKG Builder for macOS, to run the Publishing Tools | LGPL-2.1 or later; its source is at https://gitlab.winehq.org/wine/wine. Not part of this program and not covered by its licence |")
    if not rows:
        sys.exit("The private tools folder holds none of fpkg-toolkit, fpkg-cli, youtube, wine")
    notices = (notices.rstrip() + "\n\n## This edition: a private build\n\n"
               "This copy is a private build. Besides the program, its `tools` folder carries:\n\n"
               "| Folder | What | Terms |\n|---|---|---|\n" + "\n".join(rows) + "\n\n"
               "The program's own code includes no Sony software; the files above are separate from it.\n")
    notices = re.sub(r"\n{3,}", "\n\n", notices)
    os.makedirs(dest, exist_ok=True)
    with open(os.path.join(dest, "THIRD_PARTY_NOTICES.md"), "w", encoding="utf-8", newline="\n") as f:
        f.write(notices)
    licence = open(os.path.join(src, "LICENCE.txt"), encoding="utf-8").read().replace("\r", "")
    sony = re.compile(r"The program\s+includes no Sony software and does not download games, decrypt retail packages\s+or bypass DRM\.")
    if not sony.search(licence):
        sys.exit("LICENCE.txt no longer has the sentence a private build replaces")
    licence = sony.sub("The program's own code\nincludes no Sony software. This private edition also carries other parties' tools\n"
                       "and packages in its tools folder (see THIRD_PARTY_NOTICES.md); they are not part\n"
                       "of the program and not covered by this licence. The program does not download\n"
                       "games, decrypt retail packages or bypass DRM.", licence)
    with open(os.path.join(dest, "LICENCE.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(licence)


if __name__ == "__main__":
    main(*sys.argv[1:4])
