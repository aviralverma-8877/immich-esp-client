---
name: release
description: Cut a firmware release for the browser web installer (GitHub Pages in docs/). Bumps FW_VERSION, rebuilds the clean release-rj9 and release-e32r35t images, checks the manifests and commits them.
argument-hint: "<new version, e.g. 0.4.1>"
disable-model-invocation: true
---

# Release the web-installer firmware

The page at `docs/index.html` (served by GitHub Pages) flashes
`docs/firmware/rj9.bin` and `docs/firmware/e32r35t.bin` through
`docs/manifest-rj9.json` and `docs/manifest-e32r35t.json`. `scripts/merge_bin.py`
writes all four as a post-build step of the `release-*` envs.

## Steps

1. **Clean tree.** `git status` must show nothing unrelated. If it does, stop and ask.
2. **Version.** Use `$ARGUMENTS` if given; otherwise read the current
   `-DFW_VERSION=\"x.y.z\"` and propose the next one (patch for fixes, minor for
   features), then confirm with the user. `FW_VERSION` appears **twice** in
   `platformio.ini`, in `[env:immich-frame]` and `[env:e32r35t]`. Change both;
   the release envs inherit them.
3. **Build both images:**
   ```sh
   pio run -e release-rj9 -e release-e32r35t
   ```
   Each prints `[merge_bin] docs/firmware/<id>.bin  version <v>, <n> KB`. Both must
   show the new version. Release builds define `IMMICH_FRAME_RELEASE`, so
   `include/secrets.h` is never compiled in.
4. **Verify:**
   - `docs/manifest-rj9.json` and `docs/manifest-e32r35t.json` carry the new `version`
     and point at the right `firmware/<id>.bin` at offset 0.
   - The images are ~1.2-1.4 MB. Grep them for the WiFi SSID or Immich URL from
     `include/secrets.h`, if that file exists, and confirm none are present
     (`grep -c` on the .bin). Don't print the secret values themselves.
   - `git status` shows only `platformio.ini`, the two `.bin` and the two manifests,
     plus a `README.md` change if one is needed.
5. **README.** If the release changes user-visible behaviour that README.md doesn't
   describe yet, update it in the same commit.
6. **Commit** (ask first unless the user already said to commit), in the repo's style:
   a short plain-English summary followed by `(vX.Y.Z)`, e.g.
   `Separate firmware per board, web installer for both (v0.4.0)`.
7. **Push.** Only on request: pushing publishes the installer to everyone through
   GitHub Pages.
