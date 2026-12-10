"""Build GraphicsUpgrade and assemble the release package.

  uv run tools/package.py

Builds the proxy (build.bat), then writes dist/GraphicsUpgrade-<version>/ and dist/GraphicsUpgrade.zip (the same
files, in a GraphicsUpgrade-<version> folder; the zip's name stays the same so the latest release's link never changes):

  d3d9.dll               the proxy
  GraphicsUpgrade.ini    settings
  GraphicsUpgrade.md     README.md: what it does, how to install it and the settings
  GraphicsUpgrade-Modding.md  MODDING.md: fitting GraphicsUpgrade to a mod
  presets/               [lighting] sections: BtS's own, a warm fixed light, a day-night cycle
  GraphicsUpgrade/       day-night.png, the day-night cycle's colours ([lighting] LightCycleImage)
  GraphicsUpgrade/Assets/  Assets/ here. Art the game loads in place of its own and mods' (src/asset_overrides.h): coast
                         waves (art/terrain/waves) and a rippled river normal map (art/terrain/routes/rivers). And the
                         water's textures (art/GraphicsUpgrade): water_normal.dds (normal map), water_normal_1.dds
                         and _2 (more looks for the waves, [water] NormalMapToggleKey), water_env.dds
                         (environment cube), water_caustics1.dds and water_caustics2.dds (caustics)

To install, copy the folder's contents into the Beyond the Sword folder.
"""
import hashlib
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# In the GraphicsUpgrade folder itself: the day-night colours (from textures/). Other art is in Assets/.
SHIPPED_TEXTURES = ('day-night.png',)


def version():
    src = (ROOT / 'src' / 'common.h').read_text(encoding='utf-8')
    return re.search(r'#define GRAPHICSUPGRADE_VERSION "([^"]+)"', src).group(1)


def build():
    r = subprocess.run(['cmd', '/c', str(ROOT / 'build.bat')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout[-4000:], r.stderr[-4000:])
        sys.exit('build failed')


def main():
    build()
    name = f'GraphicsUpgrade-{version()}'
    dist = ROOT / 'dist'
    pkg = dist / name
    if pkg.exists():
        shutil.rmtree(pkg)
    (pkg / 'presets').mkdir(parents=True)
    (pkg / 'GraphicsUpgrade').mkdir()

    shutil.copyfile(ROOT / 'build' / 'd3d9.dll', pkg / 'd3d9.dll')
    shutil.copyfile(ROOT / 'GraphicsUpgrade.ini', pkg / 'GraphicsUpgrade.ini')
    shutil.copyfile(ROOT / 'README.md', pkg / 'GraphicsUpgrade.md')
    shutil.copyfile(ROOT / 'MODDING.md', pkg / 'GraphicsUpgrade-Modding.md')
    for p in sorted((ROOT / 'presets').glob('*.ini')):
        shutil.copyfile(p, pkg / 'presets' / p.name)
    for fn in SHIPPED_TEXTURES:
        shutil.copyfile(ROOT / 'textures' / fn, pkg / 'GraphicsUpgrade' / fn)
    shutil.copytree(ROOT / 'Assets', pkg / 'GraphicsUpgrade' / 'Assets')

    files = sorted(p for p in pkg.rglob('*') if p.is_file())
    zip_path = dist / 'GraphicsUpgrade.zip'
    with zipfile.ZipFile(zip_path, 'w', zipfile.ZIP_DEFLATED) as z:
        for p in files:
            z.write(p, Path(name) / p.relative_to(pkg))

    print(f'{name}:')
    for p in files:
        digest = hashlib.sha256(p.read_bytes()).hexdigest()[:16]
        print(f'  {p.relative_to(pkg).as_posix():36s} {p.stat().st_size:>9,d}  sha256 {digest}')
    print(f'zip: {zip_path} ({zip_path.stat().st_size:,d} bytes)')


if __name__ == '__main__':
    main()
