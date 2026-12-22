# PS5 PTM Logger

Logs PS5 temperatures and fan duty to CSV. Used for thermal testing after converting a PS5 from liquid metal to PTM7950.

## Log columns

| Column | Meaning |
| --- | --- |
| `soc0_c` | SoC sensor 0, in C |
| `soc_max_c` | Hottest SoC sensor at that moment, in C |
| `cpu_c` | CPU temperature, in C |
| `fan_raw` | Raw fan duty. Divide by 1024 for the duty fraction |

## Tested on

CFI-1215A

## Related

[PS5 APU PTM7950 cutting stencils](https://github.com/Retroteck/ps5-apu-ptm7950-stencils)
