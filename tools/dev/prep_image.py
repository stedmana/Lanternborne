# SPDX-License-Identifier: GPL-3.0-or-later
"""prep_image.py [GAME_DIR [DATA_DIR]]: make eboot.elf, boot-linked.bin and content.bin from YOUR OWN 1.09 game folder (read-only).

Same steps as tools/android/prepare_game.py, but it keeps eboot.elf, which build-apk.sh --patch-eboot needs to compile the game
patches into a test runtime. GAME_DIR is the folder with eboot.bin and sce_sys (default: $BB_GAME_DIR); DATA_DIR defaults to
$BB_GAMEDATA, else <repo>/out/dev/gamedata. The output is derived from the game: never commit or share it (out/ is git-ignored).
"""
import os
import sys
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
game = Path(sys.argv[1] if len(sys.argv) > 1 else os.environ.get('BB_GAME_DIR', ''))
data = Path(sys.argv[2] if len(sys.argv) > 2 else os.environ.get('BB_GAMEDATA', str(repo / 'out' / 'dev' / 'gamedata')))
if not game.is_dir():
    sys.exit('usage: prep_image.py GAME_DIR [DATA_DIR]   (or set BB_GAME_DIR)')
sys.path.insert(0, str(repo / 'scripts'))
import prepare, link_modules, content_profile  # noqa: E402

data.mkdir(parents=True, exist_ok=True)
prepare.prepare(game, data)
link_modules.link(game, data)
content_profile.prepare(game, data)
for p in sorted(data.iterdir()):
    print(p.name, p.stat().st_size)
