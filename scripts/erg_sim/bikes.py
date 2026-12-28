"""Bike plants derived from learned power-table CSV exports.

A learned table maps (cadence, watts) to a stored position divided by
TABLE_DIVISOR. Inverting each row gives the bike's watts(position, cadence)
surface. Cells are a mix of measured and firmware-extrapolated values (the CSV
export has no reading weights), so the surface is a plausible plant shape, not
a measured identification of every operating point.
"""

import csv
import hashlib
from pathlib import Path
import re

TABLE_DIVISOR = 10


def load_ptab(path):
    """Read a companion-app export, retaining the column of every blank cell."""
    lines = [line.strip() for line in Path(path).read_text(encoding="utf-8-sig").splitlines() if line.strip()]
    metadata = {}
    for line in lines:
        if line.startswith("#"):
            metadata.update(re.findall(r"(\w+)=(-?\d+)", line))
    rows = list(csv.reader(line for line in lines if not line.startswith("#")))
    if len(rows) < 2 or rows[0][0] != "Cadence/Power":
        raise ValueError(f"{path}: expected Cadence/Power header and cadence rows")
    watts = [int(cell.rstrip("Ww")) for cell in rows[0][1:]]
    # Some app versions label the old 38-column grid over *uniform* 30-cell
    # firmware rows. No data may be discarded or shifted to make a row fit.
    if watts == list(range(0, 1140, 30)) and all(len(row) == 31 for row in rows[1:]):
        watts = watts[:30]
    if not watts or sorted(set(watts)) != watts:
        raise ValueError(f"{path}: expected increasing watt labels")
    cadences, positions = [], []
    for cells in rows[1:]:
        if len(cells) != len(watts)+1 or not re.fullmatch(r"\d+RPM", cells[0], re.I):
            raise ValueError(f"{path}: expected one cell per watt column and an RPM label")
        cadences.append(int(cells[0][:-3]))
        positions.append([int(cell)*TABLE_DIVISOR if cell.strip() else None for cell in cells[1:]])
    if sorted(set(cadences)) != cadences or not any(p is not None for row in positions for p in row):
        raise ValueError(f"{path}: expected increasing cadence rows and at least one position")
    return {"metadata": {k: int(v) for k, v in metadata.items()}, "watts": watts, "cadences": cadences, "positions": positions}


def travel_max(table, hmax=None):
    """Physical maximum in full-scale steps.

    Some exports record HMax in stored (divided) units; recognize that when the
    table's clamp plateau equals HMax x TABLE_DIVISOR.
    """
    table_max = max(p for row in table["positions"] for p in row if p is not None)
    if hmax is not None:
        return hmax, "explicit"
    saved = table["metadata"].get("HMax")
    if saved is None:
        return table_max, "table maximum (no HMax metadata)"
    if saved*TABLE_DIVISOR == table_max and saved < table_max/2:
        return table_max, f"HMax={saved} interpreted as stored units (x{TABLE_DIVISOR}); it equals the table clamp"
    return saved, "HMax metadata"


def firmware_snapshot(path, grid, maximum, import_readings):
    """Restore exported positions with the same weights as a 0x27 row write.

    An export contains no reading counts. Never derive missing cells from the
    simulated bike or use its interpolated surface as a saved table.
    """
    table = load_ptab(path)
    if ("HMax" not in table["metadata"] or travel_max(table)[0] != maximum or
            table["watts"] != [i*grid["watt_increment"] for i in range(grid["columns"])] or
            table["cadences"] != [grid["cadence_min"]+i*grid["cadence_increment"] for i in range(grid["rows"])] or
            grid["position_divisor"] != TABLE_DIVISOR):
        raise ValueError("Export must match the firmware grid and calibrated HMax")
    cells = [[-32768, 0] if p is None else [p//TABLE_DIVISOR, import_readings]
             for row in table["positions"] for p in row]
    return dict(grid, cells=cells, quality=sum(n for _, n in cells))


def profile_from_ptab(path, base_profile, hmax=None, name=None):
    from .model import BikeConfig, equilibrium
    table = load_ptab(path)
    maximum, travel_source = travel_max(table, hmax)
    bike = dict(base_profile["bike"])
    bike.update(min_position=0, max_position=maximum, backlash_steps=0,
                surface={"cadences": table["cadences"], "watts": table["watts"], "positions": table["positions"]})
    cfg = BikeConfig(**bike)
    # Start where a typical rider would sit before ERG begins: ~100 W at 80 RPM.
    start = next((p for p in range(0, int(maximum)+1, 50) if equilibrium(cfg, p, 80) >= 100), int(maximum//2))
    floor = {rpm: round(equilibrium(cfg, 0, rpm)) for rpm in (60, 80, 100)}
    ceiling = {rpm: round(equilibrium(cfg, maximum, rpm)) for rpm in (60, 80, 100)}
    return {
        "name": name or Path(path).stem,
        "bike": bike,
        "rider": base_profile.get("rider", {}),
        "start_position": start,
        "source": {"table": Path(path).name, "sha256": hashlib.sha256(Path(path).read_bytes()).hexdigest(),
                   "travel_max_source": travel_source,
                   "dynamics": "lag, delay, noise and sample period copied from the fitted ride profile"},
        "physical_watts_at_travel_limits": {"min_position": floor, "max_position": ceiling},
        "notes": ["Surface comes from a learned table that mixes measured and extrapolated cells.",
                  "Homed coordinate 0 is the physical minimum stop; max_position is the physical maximum stop."],
    }
