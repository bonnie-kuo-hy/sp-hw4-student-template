"""Typed delay-v1 settings for trusted development cases."""

from dataclasses import dataclass

U64_MAX = 2**64 - 1
SELECTOR_CAP = 256
VERSION = "delay-v1"
DELAY_EVIDENCE = "ingredient_delay_config"
KINDS = ("noodle", "soup", "topping")  # C hook enum, separate from the mixer key codes.
PROFILES = {
    "D0": ((0, 0, 0), (0, 0, 0), (0, 0, 0)),
    "D1": ((2000, 0, 0), (200, 0, 0), (1500, 0, 0)),
    "D2": ((200, 0, 0), (3000, 0, 0), (200, 0, 0)),
    "D3": ((1000, 0, 500),) * 3,
    "D4": ((0, 0, 1000),) * 3,
    "D5": ((0, 0, 200),) * 3,
}


@dataclass(frozen=True)
class Selector:
    hook: str
    order: int
    bowl: int
    fixed_us: int
    jitter_min_us: int
    jitter_max_us: int


@dataclass(frozen=True)
class Delay:
    profile: str
    selectors: tuple[Selector, ...]
    serial_us: int
    budget_us: int

    def wire(self, seed):
        rows = "".join(
            f"{KINDS.index(s.hook)},{s.order},{s.bowl},{s.fixed_us},{s.jitter_min_us},{s.jitter_max_us};"
            for s in self.selectors
        )
        return f"{self.profile[1]},{seed},{self.budget_us},{len(self.selectors)};{rows}"


def read_delay(raw, batches, wall_ms, drain_ms):
    def uint(value, max_value=U64_MAX):
        if type(value) is not int or not 0 <= value <= max_value:
            raise ValueError(f"invalid delay integer {value!r}")
        return value

    if (not isinstance(raw, dict) or not {"profile"} <= raw.keys() <= {"profile", "overrides"} or
            not isinstance(raw["profile"], str) or raw["profile"] not in PROFILES):
        raise ValueError("invalid delay profile/settings")
    budget = uint((wall_ms - drain_ms) * 1000, U64_MAX // 1000)
    if not budget:
        raise ValueError("delay lacks drain budget")
    profile = raw["profile"]
    orders = {order: size for batch in batches for order, _, size in batch}
    selectors = {(kind, -1, -1): Selector(kind, -1, -1, *values)
                 for kind, values in zip(KINDS, PROFILES[profile])}
    overrides = raw.get("overrides", [])
    if not isinstance(overrides, list) or len(overrides) > SELECTOR_CAP - len(KINDS):
        raise ValueError("invalid delay selector count")
    fields = {"hook", "fixed_us", "jitter_min_us", "jitter_max_us"}
    used = set()
    for row in overrides:
        if (not isinstance(row, dict) or not fields <= row.keys() <= fields | {"order", "bowl"} or
                row["hook"] not in KINDS):
            raise ValueError("invalid delay selector fields")
        kind = row["hook"]
        order = uint(row["order"], 2**31 - 1) if "order" in row else -1
        bowl = uint(row["bowl"], 999) if "bowl" in row else -1
        key = (kind, order, bowl)
        if (key in used or (order >= 0 and order not in orders) or
                (bowl >= 0 and (order < 0 or kind == "soup" or bowl >= orders[order]))):
            raise ValueError("conflicting or nonmatching delay selector")
        fixed, lo, hi = (uint(row[key]) for key in ("fixed_us", "jitter_min_us", "jitter_max_us"))
        if hi < lo or fixed + hi > budget:
            raise ValueError("invalid delay range or per-ingredient budget")
        used.add(key)
        selectors[key] = Selector(kind, order, bowl, fixed, lo, hi)

    serial = 0
    for order, bowls in orders.items():
        for kind in KINDS:
            base = selectors.get((kind, order, -1), selectors[kind, -1, -1])
            for bowl in range(-1, 0) if kind == "soup" else range(bowls):
                settings = selectors.get((kind, order, bowl), base)
                serial += settings.fixed_us + settings.jitter_max_us
                if serial > budget:
                    raise ValueError("configured serial delay exceeds wall/drain budget")
    if any(s.fixed_us + s.jitter_max_us > budget for s in selectors.values()):
        raise ValueError("delay selector exceeds wall/drain budget")
    return Delay(profile, tuple(selectors.values()), serial, budget)
