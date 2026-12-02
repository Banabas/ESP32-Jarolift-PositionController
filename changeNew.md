# v1.24.2

## what's new

### WiFi reconnect while Ethernet is connected

- If WiFi and Ethernet are used at the same time (e.g. in two different networks), WiFi was only reconnected while Ethernet was **not** connected. After a disconnect that the ESP32 does not handle on its own (reason 209 "SA query timeout", reason 8 "assoc leave", e.g. when the router changes its channel), WiFi stayed offline until a restart.
- If WiFi is enabled, the controller now reconnects it every 30 s, even while Ethernet is connected. If WiFi is disabled, it is still only used as fallback while Ethernet is not connected (#15). Thanks to ruppik for the long-term tests.

### CC1101 status registers read reliably

- According to the CC1101 errata (SPI read synchronization), a status register that changes while it is read can return a wrong value. Status registers (MARCSTATE, RSSI) are now read until two consecutive values match. This avoids unnecessary re-initializations of the CC1101 caused by a single wrong read (#23, by Reinhard-M).

## changelog

- [FIX] WiFi was not reconnected after reason 209/8 while Ethernet was connected (#15)
- [FIX] CC1101 status registers are read twice and compared (errata), avoids unnecessary re-init (#23)
