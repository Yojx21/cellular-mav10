# cellular-mav10

Standalone C11 helper for Apple cellular modems: Mav10 (Qualcomm MDM9625M) over HSIC (`qmi_wwan` + `qcserial` + `rmnet`) and Mav13 over MHI/PCIe (`mhi_wwan_ctrl`).

Supported boards: `apple,n69u`, `apple,n69` (iPhone SE, Mav10) and `apple,n66`, `apple,n66m`, `apple,n71`, `apple,n71m` (iPhone 6s and 6s Plus, Mav13).

## Features
- **Read-only APFS firmware loader (`O_RDONLY` only):** reads personalized `.mbn` images, `bbticket.der`, `/bbfs/efs1.bin` (and, for Mav10, `bbcl-*` and `bbpv-*`, unwrapping `IMG4`/`IM4P` and prepending the 40-byte Mav10 header) from the device's APFS Preboot, Baseband Data, and Hardware volumes, or from `--fw-dir` (`/usr/lib/firmware/apple/mav10` or `/usr/lib/firmware/apple/mav13`). If the installed copy is missing, `boot` falls back to reading the phone's own files from iOS.
- **Sahara v2 + Apple `0xA0..0xA6` downloader:** streams firmware over `/dev/ttyUSB0` for Mav10 or the MHI chardev `/dev/wwan0sahara0` for Mav13 until the modem enters mission mode and its QMI port (`/dev/cdc-wdm0` for Mav10, `/dev/wwan0qmi0` for Mav13) appears.
- **QMI client (QMUX over the QMI chardev):**
  - Apple BSP (`0xE2`) activation (Mav10: `0xB008`, `0xB001`, `0xB004`, `0xB003`, `0xB002`; Mav13: `0xB00C` ActivationRegister and `0xB00D` ActivationSetTicket) and RF calibration check (`0xE009`, `0xE018`).
  - `DMS` operating mode online, `NAS` serving-system check, `WDS` data session + `0x00A2` mux bind (mux 1 on the PCIe endpoint for Mav13), and `WMS` `0x0020` GSM 7-bit SMS submit.
- **`rmnet` network setup over Netlink:** configures the modem netdev (`disable_ipv6=1`, MTU `16383`; on Mav10 the `qmi_wwan` netdev resolved from `/sys/class/usbmisc/<cdc>/device/net`, falling back to `wwan0`, also gets `raw_ip=Y`, `pass_through=Y`; on Mav13 it is `mhi_hwip0`, which has no QMI function) and creates `rmnet0` (`mux_id=1`, `RMNET_FLAGS_INGRESS_DEAGGREGATION | RMNET_FLAGS_EGRESS_APPLE_TRAILER`).

Zero external libraries; uses only libc and Linux kernel UAPI headers.

## Usage
```sh
cellular-mav10 check-board [--compat /proc/device-tree/compatible]
cellular-mav10 boot [--blk /dev/nvme0n1p1 | --fw-dir DIR] [--tty /dev/ttyUSB0] [--sahara /dev/wwan0sahara0] [--cdc /dev/cdc-wdm0]
cellular-mav10 activate --ticket /var/lib/cellular/activation-ticket.der
cellular-mav10 status
cellular-mav10 data-up [--apn orange] [--mux-id 1]
cellular-mav10 up [--ticket /var/lib/cellular/activation-ticket.der] [--apn orange] [--no-data]
cellular-mav10 sms --to +33600000000 --text "Hello"
```

The board detects the modem type automatically: Mav13 boards use `/dev/wwan0sahara0`, `/dev/wwan0qmi0` and `/usr/lib/firmware/apple/mav13`; Mav10 boards use `/dev/ttyUSB0`, `/dev/cdc-wdm0` and `/usr/lib/firmware/apple/mav10`. Explicit `--fw-dir`, `--sahara`, `--tty` and `--cdc` options override the defaults.

With `up --no-data`, `up` stops after loading firmware and sending the activation ticket, leaving the QMI data connection to ModemManager/NetworkManager (as Plasma Mobile expects).

The systemd unit (`cellular-mav10.service`) runs as root and starts only when `/etc/cellular/enabled` exists and `ExecCondition=/usr/bin/cellular-mav10 check-board` matches a supported board. No udev rule is installed; distributions that want non-root access to the modem channels should provide their own policy. If `/var/lib/cellular/activation-ticket.der` is present, `up` sends it over BSP `0xB002` (Mav10) or `0xB00D` (Mav13); otherwise it registers without a ticket and still brings up data where supported.
