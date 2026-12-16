# cellular-mav10

Standalone C11 helper for Apple Mav10 (Qualcomm MDM9625M) modems over HSIC (`qmi_wwan` + `qcserial` + `rmnet`).

## Features
- **Read-only APFS firmware loader (`O_RDONLY` only):** reads personalized `.mbn` images, `bbticket.der`, `/bbfs/efs1.bin`, `bbcl-*`, and `bbpv-*` (unwrapping `IMG4`/`IM4P` and prepending the 40-byte Mav10 header) from the device's APFS Preboot, Baseband Data, and Hardware volumes, or from `--fw-dir`.
- **Sahara v2 + Apple `0xA0..0xA6` downloader:** streams firmware over `/dev/ttyUSB0` (`05c6:9008`) until AMSS mission mode (`05c6:9011`, `/dev/cdc-wdm0`, `wwan0`) enumerates.
- **QMI client (QMUX over `/dev/cdc-wdm0`):**
  - Apple BSP (`0xE2`) activation (`0xB008`, `0xB001`, `0xB004`, `0xB003`, `0xB002`) and RF calibration check (`0xE009`, `0xE018`).
  - `DMS` operating mode online, `NAS` serving-system check, `WDS` data session + `0x00A2` mux bind, and `WMS` `0x0020` GSM 7-bit SMS submit.
- **`rmnet` network setup over Netlink:** configures `wwan0` (`raw_ip=Y`, `pass_through=Y`, `disable_ipv6=1`, MTU `16383`) and creates `rmnet0` (`mux_id=1`, `RMNET_FLAGS_INGRESS_DEAGGREGATION | RMNET_FLAGS_EGRESS_APPLE_TRAILER`).

Zero external libraries; uses only libc and Linux kernel UAPI headers.

## Usage
```sh
cellular-mav10 check-board [--compat /proc/device-tree/compatible]
cellular-mav10 boot [--blk /dev/nvme0n1p1 | --fw-dir DIR]
cellular-mav10 activate --ticket /var/lib/cellular/activation-ticket.der
cellular-mav10 status
cellular-mav10 data-up [--apn orange] [--mux-id 1]
cellular-mav10 up [--ticket /var/lib/cellular/activation-ticket.der] [--apn orange]
cellular-mav10 sms --to +33600000000 --text "Hello"
```

The systemd unit (`cellular-mav10.service`) starts only when `/etc/cellular/enabled` exists and `ExecCondition=/usr/bin/cellular-mav10 check-board` matches `apple,n69u` or `apple,n69` (iPhone SE 1st gen). If `/var/lib/cellular/activation-ticket.der` is present, `up` sends it over BSP `0xB002`; otherwise it skips activation and still brings up data where supported.
