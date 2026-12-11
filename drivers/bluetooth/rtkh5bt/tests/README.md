# Host tests

```bash
tests/run_tests.sh
```

This builds the sources the driver uses, `h5.c`,
`rtlfw.c` and `rtkboot.c`, with clang under ASan and UBSan, and runs
them. Expect `25231 checks, 0 failures` in about a second.

- **`h5ref.py`** is an independent H5 encoder and Realtek patch extractor,
  written from the Bluetooth Core specification (Vol 4, Part D) and the
  btrtl file formats, not from the C code. It writes `captures/`:
  - single reference frames (`frames.txt`) and the CRC check value
    (`crc.txt`);
  - a controller byte stream with junk, a doubled delimiter, a duplicate
    reliable frame, a CRC frame with escaped payload bytes, a bad-CRC
    frame, a bad-header frame and an ACL packet
    (`controller_stream.bin`), with the packets that must come out of it
    (`controller_stream.expect`);
  - the exact bytes btrtl would download for ROM versions 0 and 1
    (`download_rom*.bin`).
- **`test_rtkh5bt.c`** checks the C code against those captures, then
  runs the full bring-up against a simulated RTL8852BS. The controller
  is a second `H5_LINK` on a wire that tracks each side's baud rate and
  can lose frames and corrupt bytes. It covers clean, lossy and noisy
  lines and the failure paths. See STATUS.md for the list.

No byte stream has been captured from the real controller yet. The
first hardware run (README test T1) and `VitaBluetoothProbe.efi` will
give one. Add it to `captures/` as a decode test when it exists.
