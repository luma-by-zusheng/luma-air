"""Generate build-only GPIO definitions from hardware/spec.yaml."""

from pathlib import Path
import re
import sys

import yaml


def ohms(value: str) -> int:
    match = re.fullmatch(r"\s*(\d+(?:\.\d+)?)\s*([kKmM]?)\s*", value)
    if not match:
        raise ValueError(f"unsupported divider value: {value!r}")
    return round(float(match.group(1)) * {"": 1, "k": 1000, "m": 1000000}[match.group(2).lower()])


def main() -> None:
    spec_path, output_path = map(Path, sys.argv[1:3])
    spec = yaml.safe_load(spec_path.read_text(encoding="utf-8"))
    pins = {
        "KEY1": spec["buttons"]["gpio_mapping"]["scene_slot_1"],
        "KEY2": spec["buttons"]["gpio_mapping"]["scene_slot_2"],
        "KEY3": spec["buttons"]["gpio_mapping"]["scene_slot_3"],
        "LED_A": spec["status_light"]["drive"]["channel_a_gpio"],
        "LED_B": spec["status_light"]["drive"]["channel_b_gpio"],
        "BATT_ADC": spec["battery"]["adc"]["gpio"],
        "CHG_EN": spec["charger"]["ce_control"]["gpio"],
        "CHG_CHRG_N": spec["charger"]["chrg_status"]["gpio"],
        "CHG_STDBY_N": spec["charger"]["stdby_status"]["gpio"],
    }
    if len(set(pins.values())) != len(pins):
        raise ValueError("diagnostic GPIOs overlap in spec.yaml")
    upper, lower = map(ohms, spec["battery"]["adc"]["divider"].split("/"))
    if lower <= 0:
        raise ValueError("invalid battery divider")
    # One nominal full charge, in minutes, from the spec's own numbers. The
    # charge current is a range there, so take its midpoint rather than the
    # single nominal value; the resulting cycle estimate is documented as an
    # estimate wherever it is shown.
    capacity_mah = int(spec["battery"]["capacity_mah"])
    current_range = spec["charger"]["charge_current_nominal_range_ma"]
    if len(current_range) != 2 or current_range[0] <= 0:
        raise ValueError("invalid charge current range in spec.yaml")
    midpoint_ma = (float(current_range[0]) + float(current_range[1])) / 2
    minutes_per_cycle = round(capacity_mah * 60 / midpoint_ma)
    if capacity_mah <= 0 or minutes_per_cycle <= 0:
        raise ValueError("invalid battery capacity in spec.yaml")
    lines = ["// Generated from hardware/spec.yaml; do not edit.", "#pragma once"]
    lines.extend(f"#define AIR_GPIO_{name} GPIO_NUM_{number}" for name, number in pins.items())
    lines.extend((
        f"#define AIR_BATT_DIVIDER_UPPER_OHM {upper}",
        f"#define AIR_BATT_DIVIDER_LOWER_OHM {lower}",
        f"#define AIR_BATT_CAPACITY_MAH {capacity_mah}",
        f"#define AIR_BATT_CHARGE_MINUTES_PER_CYCLE {minutes_per_cycle}",
        "",
    ))
    output_path.parent.mkdir(parents=True, exist_ok=True)
    content = "\n".join(lines)
    if not output_path.exists() or output_path.read_text(encoding="utf-8") != content:
        output_path.write_text(content, encoding="utf-8")


if __name__ == "__main__":
    main()
