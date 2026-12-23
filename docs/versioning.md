# Firmware versioning

`VERSION` is the source for the firmware version. Update it with
`CHANGELOG.md` when a compatible fix or feature is ready.

- **Patch** for backward-compatible fixes.
- **Minor** for backward-compatible features or deprecations.
- **Major** for breaking changes to supported interfaces, settings,
  commissioning, or the update path.

Track pending work under **Unreleased**. Rebuilds, documentation, and
internal changes without a user-visible behavior change do not need a bump.
Keep `VERSION_TWEAK` at zero and `EXTRAVERSION` empty. The production and
diagnostic UF2s report the same `MAJOR.MINOR.PATCH` string in Matter Basic
Information.

The numeric Matter software version retains Zephyr's existing byte layout
`(major << 24) | (minor << 16) | (patch << 8)`. Incrementing the semantic
version also increments the number used for Matter OTA ordering.

`scripts/package_release.sh` uses the firmware version for the package label.
An explicit label is also supported and is recorded separately from the
firmware version in the manifest.
