# Changelog

## Unreleased

## 4.0.0 (2026-12-22)

- Changed the Matter serial to `TENV-` plus five zero-padded decimal digits
  derived from the factory ID. Units updated from earlier firmware will
  report the new serial format.
- Added an optional production UF2 with Matter temperature sharing enabled by
  default. The standard UF2 defaults to sharing off. Diagnostic builds can
  persist a per-fabric override with `temp_share`.
- Initialized the OTA requestor status to Idle in stock-bootloader UF2 builds
  so Matter controllers can display the installed firmware status.
- Made the FICR-derived serial provider mandatory across UF2 profiles and
  removed the serial from application boot logs.
- Adopted semantic firmware versioning for Matter and release packages.
