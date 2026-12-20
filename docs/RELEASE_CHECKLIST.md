# Red Skies 1.25.0 release checklist

1. Review the staged diff and run `git diff --cached --check`. Exclude disc data, generated code, local packs, caches, logs and build output. Check [vendor hashes](VENDOR_SHA256.txt) and [third-party notices](../THIRD_PARTY_NOTICES.md).
2. Build with `build.bat` using a local game copy. Verify the icon with `tools/Verify-RedSkiesIcon.ps1`.
3. Run the [terrain regression and flight check](TERRAIN_STABILITY.md) and inspect [shadow coverage](RT_SHADOW_STABILITY.md). Check camera cuts, HDR, fog, water and frame generation in gameplay.
4. Run `release.bat` and test the resulting player package in a clean directory. Confirm the package excludes game files and translated code. Follow the [asset guide](ASSETS.md) for optional content.
5. Check that the package includes the refinement scripts and an empty models folder. Exclude private Python installations, model weights, generated maps, game dumps and partial jobs.
6. Match the release tag to the version in CMakeLists.txt and include the player instructions and changelog.
