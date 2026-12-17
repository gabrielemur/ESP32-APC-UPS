# Web Flasher (Parked / Disabled)

The browser-based Web Serial flasher is currently **parked** and not published to GitHub Pages.

## Contents
- `index.html`: Self-contained ESP Web Tools flasher page (`__VERSION__` template).
- `build_flasher_manifests.py`: Generates and validates `manifest*.json` alongside `esp-apc-<version>-factory.bin`.
- `pages.yml.disabled`: GitHub Actions Pages deployment workflow (moved out of `.github/workflows/` so it does not run).

## How to Re-enable
1. Move workflow and script back into `.github/`:
   ```bash
   git mv docs/flasher/pages.yml.disabled .github/workflows/pages.yml
   git mv docs/flasher/build_flasher_manifests.py .github/scripts/build_flasher_manifests.py
   ```
2. Restore the `pages` job in `.github/workflows/release.yml` calling `./.github/workflows/pages.yml`.
3. Add Web Flasher links and instructions back to `README.md`.
4. Ensure GitHub repository **Settings → Pages** source is set to **GitHub Actions**.
