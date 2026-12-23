# Device serial numbers

TinyENV reports `TENV-12345`-style serials in Matter Basic Information on
endpoint 0. The firmware derives the number from the factory ID on each boot,
so reflashing the same board yields the same serial. Check each new serial
against the order or support inventory before labeling a unit.

## Generating the suffix

1. Build an ASCII string from the platform name, a literal colon, and the
   zero-padded uppercase hexadecimal ID. For nRF52840, use `nrf52840:` plus
   16 hex digits with FICR `DEVICEID[1]` before `DEVICEID[0]`. For ESP32-C6,
   use `esp32c6:` plus the 12 hex digits of the eFuse factory base MAC in
   byte order.
2. Compute SHA-256 over that string. Interpret the first eight digest bytes
   as an unsigned big-endian integer and take its remainder modulo 100,000.
3. Format the remainder as five decimal digits with leading zeros. Use
   `TENV-` for TinyENV and `WENV-` for WALL-Env.

For synthetic test inputs, `nrf52840:0123456789ABCDEF` yields `TENV-21023`
and `esp32c6:020000000001` yields `WENV-48038`. Allow for duplicates in the
five-digit space by checking the complete prefixed serial in the inventory.
