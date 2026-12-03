"""USB card reader (mass storage device) for the ESP32-S3.

Presents the SD card to a PC as a USB mass-storage volume, and takes it back,
at runtime: the Type-C port stops being a USB host and becomes a USB *device*
instead. Only one of the two can exist at a time - the ESP32-S3 has a single
internal USB PHY - so the host stack is torn down first and rebuilt afterwards.

Two halves are involved:

* ``H:\\Github\\esphome/esphome/components/usb_host`` gained a client/host
  lifecycle (``USBClient::stop()``, ``USBHost::shutdown()``) that this component
  drives; without it the OTG peripheral cannot be taken away from ``usb_host``.
* this repository's ``components/sd_mmc_card`` gained
  ``prepare_raw_card()``/``release_raw_card()`` to hand the card over at block
  level (no FATFS).

The switch platform lives in ``switch/`` (``platform: usb_msc``).
"""

import esphome.codegen as cg

CODEOWNERS = ["@Cookie987"]

usb_msc_ns = cg.esphome_ns.namespace("usb_msc")
