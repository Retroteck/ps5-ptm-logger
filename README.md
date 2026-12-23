# PS5 PTM Logger

A read-only PS5 payload that logs SoC temperature, CPU temperature and fan duty to CSV, with a live dashboard in your browser. Originally built for thermal testing after converting a PS5 from liquid metal to PTM7950.

It only reads sensors. It does not control the fan, change clocks or write system settings.

## Download

Grab `ps5-thermal-logger.elf` from the [Releases page](https://github.com/Retroteck/ps5-ptm-logger/releases/latest). You only need to build it yourself if you want to change the code.

## Features

- Samples every 5 seconds, with an on-screen notification every 15 seconds
- Dashboard on port 9090 with live readings, min/average/max and a rolling 20 minute chart
- CSV download from the browser, no FTP needed
- Every session gets its own file, so old logs are never overwritten

## Requirements

- A PS5 that can already load ELF payloads

Only needed if you build it yourself:

- [ps5-payload-dev SDK](https://github.com/ps5-payload-dev/sdk), installed at `/opt/ps5-payload-sdk` by default
- `make` and `python3`

## Build

```sh
make
```

If the SDK is somewhere else:

```sh
make PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
```

This produces `ps5-ptm-logger.elf`. To test the dashboard and CSV code on a PC with simulated readings, run `make host-test`.

## Usage

1. Send `ps5-thermal-logger.elf` (or `ps5-ptm-logger.elf` if you built it yourself) to the console with your usual ELF loader.
2. Open `http://<PS5-IP>:9090/` and click **Start logging**.
3. Click **Stop logging**, then **Download latest CSV**.

Logs also stay on the PS5 in `/data/ptm_logs/`.

It can be controlled from a terminal too:

```sh
curl http://<PS5-IP>:9090/status
curl -H 'X-PTM-Control: 1' -X POST http://<PS5-IP>:9090/start
curl -H 'X-PTM-Control: 1' -X POST http://<PS5-IP>:9090/stop
curl -o ptm-latest.csv http://<PS5-IP>:9090/csv
curl -H 'X-PTM-Control: 1' -X POST http://<PS5-IP>:9090/exit
```

## CSV columns

| Column | Meaning |
| --- | --- |
| `sample` | Sample number, starting at 0 |
| `elapsed_s` | Seconds since logging started |
| `unix_time` | Console clock |
| `soc0_c` | SoC sensor 0, in C |
| `soc_max_c` | Hottest SoC sensor at that moment, in C |
| `soc_max_id` | Which sensor was hottest |
| `cpu_c` | CPU temperature, in C |
| `fan_raw` | Raw fan duty, 0 to 1024 |
| `fan_percent_1024` | Fan duty in percent (`fan_raw` / 1024) |
| `fan_percent_div10` | `fan_raw` / 10, kept for comparison with older logs |

A failed reading is left as an empty cell.

## Notes

- Fan duty is what the console is commanding, not measured RPM.
- **There is no login on port 9090.** Use it on a trusted home network and never expose it to the internet.

## Tested on

CFI-1215A

## Related

[PS5 APU PTM7950 cutting stencils](https://github.com/Retroteck/ps5-apu-ptm7950-stencils)

## License

GPL-3.0-only
