"""Host regression for the exact Jinja page template embedded in air_ha.c.

Requires Jinja2 on the development host; does not contact Home Assistant.
"""
import ast
import json
import re
from pathlib import Path
from types import SimpleNamespace

from jinja2 import Environment, StrictUndefined


source = (Path(__file__).parents[1] / "main/air_ha.c").read_text(encoding="utf-8")
start = source.index("    static const char body[] =", source.index("esp_err_t air_ha_search_targets("))
end = source.index("    char page_number[16];", start)
fragments = re.findall(r'"(?:\\.|[^"\\])*"', source[start:end])
assert fragments, "HA template literals were not found"
body = "".join(ast.literal_eval(piece) for piece in fragments)
env = Environment(undefined=StrictUndefined)
env.filters["to_json"] = lambda value: json.dumps(value, ensure_ascii=False)

entities = [
    SimpleNamespace(entity_id=f"light.demo_{i}", name=f"测试灯具 {i}")
    for i in range(1, 65)
]
entities.insert(0, SimpleNamespace(entity_id="light.desk", name="书桌灯"))
states = SimpleNamespace(light=entities, switch=[], scene=[], script=[])


def page(query: str, offset: int):
    # Same composition as air_ha_search_targets(): JSON literal prevents
    # user data from escaping into Jinja syntax.
    template = (
        "{% set q = "
        + json.dumps(query.lower(), ensure_ascii=False)
        + " %}{% set off = "
        + str(offset)
        + body
    )
    rendered = env.from_string(template).render(states=states)
    try:
        return json.loads(rendered)
    except json.JSONDecodeError:
        print("HA template result:", repr(rendered[:450]))
        raise


first = page("", 0)
assert len(first["items"]) == 8 and first["more"] is True
assert first["items"][0] == {"id": "light.desk", "name": "书桌灯"}
# HA render_template normally returns rendered JSON as a string under the
# requested key. Some installations may return a native JSON value.
for wrapped in (
    {"targets": json.dumps(first, ensure_ascii=False)},
    {"targets": first},
):
    received = wrapped["targets"]
    assert (json.loads(received) if isinstance(received, str) else received) == first
last = page("", 64)
assert len(last["items"]) == 1 and last["more"] is False
found = page("测试灯具 43", 0)
assert found == {"items": [{"id": "light.demo_43", "name": "测试灯具 43"}], "more": False}
assert page("no-match", 0) == {"items": [], "more": False}
assert page('"}}{% set ns.found = 5000 %}', 0) == {"items": [], "more": False}
print("PASS product HA search: Unicode, 8-item pages, last page, no-match, template injection")
