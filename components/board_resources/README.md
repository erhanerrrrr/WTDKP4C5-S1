# Board resource evidence

`board_resources` reports configured GPIO ownership without changing peripheral
state. A failed C5 transport check must not stop camera, TinyF, local speech, or
I2S startup; it only prevents ESP-Hosted from driving conflicting pins.

## Confirmed locally

- `docs/WTDKP4C5-S1-1V1_SCH_V1.0.pdf` identifies camera SCCB nets on P4
  GPIO7/GPIO8 and reserves USB D+/D- aliases on GPIO20/GPIO19.
- The camera Kconfig identifies the connector XCLK route as GPIO20.
- TinyF Kconfig identifies J2-37 as GPIO10/UART1 TX and J2-30 as GPIO11/UART1
  RX.
- `README.md` and `README_CN.md` state that this board uses SDIO for P4-C5
  communication. Their historical monitor log shows successful SDIO startup
  while resetting the slave through GPIO13.

## Not confirmed by the carrier schematic

The carrier schematic exposes C5 and P4 pins, but it does not document the
module-internal P4-C5 data routing. The product defaults now reproduce the
same-board historical runtime log with SDIO1 CMD=19, CLK=18, D0=14, D1=15,
D2=16, D3=17 and reset=13. This removes the clean esp-hosted 2.0.13 defaults'
collisions with camera XCLK and microphone pins, but source history alone does
not prove the exact current module revision or matching C5 slave firmware.

After the exact module revision, transport pins, reset net, and matching C5
firmware are verified on hardware, the non-sensitive
`BOARD_RESOURCES_C5_PINOUT_CONFIRMED` option can be enabled manually. Strict
build-time collision checking is available through
`BOARD_RESOURCES_STRICT_BUILD_CHECK`.
