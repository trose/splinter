# Changelog

## Unreleased

- BLE 5 advertising sets now start and refresh one at a time by default. With
  four sets and a 69-second identity lifetime, one identity changes every 17.25
  seconds. Set `SPLINTER_STAGGER_REFRESH` to `0` to refresh all sets together,
  or change `SPLINTER_IDENTITY_LIFETIME_SECONDS` to adjust the lifetime.
