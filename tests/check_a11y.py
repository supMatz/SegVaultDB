# U2: legge l'albero AT-SPI di SegVault come fa Orca e preme la scheda "Designer" tramite l'azione AT-SPI.
import sys, time
import gi
gi.require_version("Atspi", "2.0")
from gi.repository import Atspi

def find_app():
    for _ in range(100):
        d = Atspi.get_desktop(0)
        for i in range(d.get_child_count()):
            a = d.get_child_at_index(i)
            if a and a.get_name() == "SegVault":
                return a
        time.sleep(0.1)
    return None

def walk(o, out):
    out.append(o)
    for i in range(o.get_child_count()):
        walk(o.get_child_at_index(i), out)
    return out

def nodes(app):
    return [(o.get_role(), o.get_name(), o) for o in walk(app, [])]

app = find_app()
if not app:
    sys.exit("no SegVault application on the accessibility bus")
time.sleep(1)
ns = nodes(app)
R = Atspi.Role
names = lambda role: [n for r, n, _ in ns if r == role]
tabs = [o for r, n, o in ns if r == R.PAGE_TAB and n == "Designer"]
problems = []
if R.FRAME not in [r for r, _, _ in ns]: problems.append("no frame")
if "Run" not in names(R.PUSH_BUTTON): problems.append("no 'Run' push button: %r" % names(R.PUSH_BUTTON))
if not tabs: problems.append("no 'Designer' page tab: %r" % names(R.PAGE_TAB))
if not names(R.TEXT): problems.append("no text field")
if any(r == R.PUSH_BUTTON and not n for r, n, _ in ns): problems.append("a push button without a name")
if not problems:
    ext = tabs[0].get_extents(Atspi.CoordType.SCREEN)
    if ext.width <= 0 or ext.height <= 0: problems.append("the Designer tab has no extents")
    tabs[0].do_action(0)
    for _ in range(50):
        time.sleep(0.1)
        if [1 for r, n, o in nodes(app) if r == R.PAGE_TAB and n == "Designer"
                                  and o.get_state_set().contains(Atspi.StateType.SELECTED)]:
            break
    else:
        problems.append("pressing the Designer tab through AT-SPI did not switch page")
if problems:
    sys.exit("; ".join(problems))
print("a11y ok: %d nodes" % len(ns))
