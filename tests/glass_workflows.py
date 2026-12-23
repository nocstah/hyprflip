#!/usr/bin/env python3
"""Nothing flickers while a card turns: in every effect, the first and the last frames look like the picture at rest,
and an app comes into view as it is by then.

Hyprglass paints a window's glass into the scene, outside the picture that a turn moves, and a snapshot of a window
holds no blur either. Turned without either, the windows showed another background in the first frame of a turn and
their own again in the last. Here see-through windows float as a card over a window full of text, in a fresh nested
session: with glass that shows the wallpaper, with glass that blurs what is behind it, and with Hyprland's own blur.
Every turn is slow, so its first and last frames have hardly moved, and only such a change can tell them from rest.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import time

from PIL import Image, ImageChops
from control import environment, session_windows

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('session', type=Path)
parser.add_argument('--hyprglass', type=Path, required=True)
parser.add_argument('--plugin', type=Path, default=Path(__file__).resolve().parent.parent / 'build/hyprflip.so')
parser.add_argument('--only', choices=('effects', 'swipe', 'wake', 'unload'), help='run only this part')
args = parser.parse_args()
env = environment(args.session)
root = args.session.parent
config = root / 'hyprland.lua'; original = config.read_text()
processes, checks, extra = [], [], []
X, Y, W, H = 180, 90, 900, 600    # the card
MARGIN, CELL = 60, 12             # the picture shows this much around it, in cells of this size
LIMIT = 4                         # of 255, for the cell that changes most
BORDER = '"rgba(203060ff)"'       # with the focus or without it
DURATION = 1500                   # 100 ms of it hardly move a card
FLIPS, SNAPSHOTS = ('flip', 'vertical'), ('fade', 'dissolve', 'portal')
XRAY = 'hyprglass_enabled', 'hyprglass_preset_turn_wallpaper'    # shows the wallpaper, not the window behind


def ctl(*arguments):
    result = subprocess.run(['hyprctl', *arguments], env=env, capture_output=True, text=True, timeout=8)
    output = result.stdout.strip()
    if result.returncode or output.startswith('error') or 'Lua error' in output or 'could not be loaded' in output:
        raise AssertionError((arguments, output, result.stderr))
    return output
def status(): return json.loads(ctl('hyprflip', 'status'))
def windows(): return {w['class']: w for w in json.loads(ctl('-j', 'clients'))}
def passed(message): checks.append(message); print('PASS', message, flush=True)
def wait(fn, what, seconds=8):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if fn(): return
        time.sleep(.01)
    raise AssertionError('Timed out: ' + what)
def spawn(name, command, *options):
    processes.append(subprocess.Popen(
        ['foot', '--config', '/dev/null', '--app-id', name, '--title', name, *options, 'sh', '-c', command],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    wait(lambda: name in windows(), name)
    return windows()[name]['address']
def see_through(name): return spawn('hyprflip-glass-' + name, f'echo {name}; cat', '-o', 'colors-dark.alpha=0.3')
def others():
    """Two more windows, for the first part that needs them. Before that they would show beside an edge-on card."""
    if not extra: extra.extend(map(see_through, ('second', 'third'))); time.sleep(1)
    return extra


def picture():
    """The card and what is around it, in cells: a change of the background counts, a pixel's motion does not."""
    path = root / 'glass.ppm'
    subprocess.run(['grim', '-l', '1', '-t', 'ppm', str(path)], env=env, check=True, timeout=8)
    image = Image.open(path).convert('RGB').crop((X - MARGIN, Y - MARGIN, X + W + MARGIN, Y + H + MARGIN))
    return image.resize((image.width // CELL, image.height // CELL), Image.BOX)
def cells(left, top, right, bottom):
    """A part of the card, given in shares of its size, as a box of whole cells."""
    return [round((MARGIN + share * size) / CELL) for share, size in ((left, W), (top, H), (right, W), (bottom, H))]
def change(first, second, part):
    difference = ImageChops.difference(first.crop(part), second.crop(part))
    return max(high for _, high in difference.getextrema())
GLASS = cells(.3, .2, .94, .92)      # shows only what lies behind: no text, no edge
CORNER = cells(.03, .03, .2, .2)     # free while the card is edge-on
WHOLE = cells(-.03, -.03, 1.03, 1.03)


def settled():
    """The picture once nothing moves in it any more."""
    last = picture()
    for _ in range(40):
        time.sleep(.2); now = picture()
        if change(last, now, WHOLE) == 0 and min(high for _, high in now.crop(GLASS).getextrema()) > 150: return now
        last = now
    raise AssertionError('The window behind the card does not come to rest')
def rest():
    wait(lambda: not status()['animating'], 'rest'); time.sleep(.15)
    return picture()
def turn(card):
    """Turns the card over. Returns how much the glass changes in the first frames, in the middle and in the last ones,
    and how far the corner is from the picture without a card then; None when a picture came too late to tell."""
    before = rest()
    ctl('hyprflip', f'card {card} face {2 - status()["containers"][0]["active"]}')
    first = picture(); state = status()
    assert state['animating'] and not state['last_fallback'], state
    if state['progress'] > .12: return rest() and None
    wait(lambda: status()['progress'] > .47, 'the middle'); middle = picture(); now = status()
    if not now['animating'] or now['progress'] > .55: return rest() and None
    tags = {tag for window in windows().values() for tag in window['tags']}
    assert 'hyprglass_disabled' not in {tag.rstrip('*') for tag in tags}, tags
    last = None
    while (now := status())['animating']:
        if now['progress'] > .93:
            frame = picture()
            last = frame if status()['animating'] else last
    after = rest()
    if not last: return None
    return [change(before, first, GLASS), change(before, middle, GLASS), change(last, after, GLASS),
            change(bare, middle, CORNER)]
def check(card, name, effect, turns=2):
    ctl('repl', 'hl.config({plugin={hyprflip={transition="' + effect + '"}}})')
    done = 0
    for _ in range(8):
        measured = turn(card)
        if not measured: continue
        first, middle, last, corner = measured; state = status()
        assert first <= LIMIT and last <= LIMIT, f'{name}, {effect}: a jump of {first} at the start, {last} at the end'
        # Two sides alike: a fade between them has nothing to show. A flip has turned away what it shows.
        assert effect != 'fade' or middle <= LIMIT, f'{name}, {effect}: {middle} off in the middle'
        assert effect not in FLIPS or corner <= LIMIT, f'{name}, {effect}: {corner} is left where the card was'
        glass = state['turn_glass']
        assert not glass['missed'] and bool(glass['drawn']) == (name != 'blur'), (name, effect, glass)
        assert not state['last_fallback'], state['last_fallback']
        done += 1
        if done == turns: break
    assert done == turns, f'{name}, {effect}: the pictures came too late to compare'
def config_with(glass, *tags):
    rules = ''.join(f'\nhl.window_rule({{match={{class="hyprflip-glass-.*"}},tag="+{tag}"}})' for tag in tags)
    config.write_text(original + f'''
hl.config({{
    general={{col={{active_border={BORDER},inactive_border={BORDER}}}}},
    group={{col={{border_active={BORDER},border_inactive={BORDER},
                border_locked_active={BORDER},border_locked_inactive={BORDER}}}}},
    decoration={{shadow={{enabled=true,range=40,render_power=2,color="rgba(000000cc)"}}}},
    plugin={{hyprflip={{duration_ms={DURATION},notifications=false}}}}
}})
hl.plugin.hyprglass.config({{enabled={glass},manage_window_blur=true}})
hl.plugin.hyprglass.preset("turn_wallpaper", {{glass_opacity=1.0,blur_strength=1.0,blur_iterations=2,xray=true}})
hl.window_rule({{match={{class="hyprflip-glass-.*"}},float=true,size="{W} {H}",move="{X} {Y}"}}){rules}
''')
    ctl('reload'); assert not ctl('configerrors').strip(); time.sleep(.6)
def build(*sides):
    words = ['front', 'back', 'face']
    ctl('hyprflip', f'restore quiet floating 0 0 {X} {Y} {W} {H} ' + ' '.join(
        f'{word} horizontal {side[0]} ' + ' '.join(f'{pane}:1' for pane in side) for word, side in zip(words, sides)))
    time.sleep(1)
    container = status()['containers'][0]
    assert container['box'] == [X, Y, W, H] and len(container['faces']) == len(sides), container
    return container['id']


def effects():
    """Every effect, with every kind of background, between two sides of one window."""
    card = build([front], [back])
    turn(card); turn(card)    # what every turn needs is made once
    for name, glass, tags, effects in (
            ('glass', 'false', XRAY, (*FLIPS, 'slide', *SNAPSHOTS)),
            ('live glass', 'true', (), ('flip', 'slide', 'fade')), ('blur', 'false', (), ('flip', 'slide', 'fade'))):
        config_with(glass, *tags)
        assert change(bare, rest(), GLASS) > 4 * LIMIT, f'{name}: nothing shows through the windows'
        for effect in effects: check(card, name, effect, 2 if name == 'glass' else 1)
        passed(f'{name}: nothing jumps in ' + ', '.join(effects))
    ctl('hyprflip', f'card {card} ungroup'); time.sleep(.6)
def swipe():
    """A card of three sides, one of two windows, held anywhere on its way by three fingers."""
    second, third = others(); card = build([front], [back, second], [third])
    ctl('dispatch', f'hl.dsp.cursor.move({{x={X + W // 2},y={Y + H // 2}}})')
    def move(share): ctl('hyprflip', f'swipe move {-share * W} 16'); time.sleep(.5); return picture()
    before = rest(); ctl('hyprflip', 'swipe begin 3')
    held = move(.0002); assert (jump := change(before, held, WHOLE)) <= LIMIT, f'A swipe starts with a jump of {jump}'
    held = move(.5498); move(.15); again = move(-.15)
    assert (jump := change(held, again, WHOLE)) <= LIMIT, f'The side that comes to life in a swipe jumps by {jump}'
    held = move(.4498); ctl('hyprflip', 'swipe end'); after = rest()
    assert (jump := change(held, after, GLASS)) <= LIMIT, f'A swipe ends with a jump of {jump}'
    state = status(); assert not state['turn_glass']['missed'] and state['containers'][0]['active'] == 1, state
    passed('a swipe over three sides looks the same at rest and under way')
    ctl('hyprflip', f'card {card} ungroup'); time.sleep(.6)
def wake():
    """An app that keeps drawing, as a browser does, has to stop when it goes out of sight. It comes into view as it is
    by then, not as it was."""
    sign = root / 'glass-green'; sign.unlink(missing_ok=True)
    paint = lambda color: f"printf '\\033]11;#{color}\\007'; sleep .05; "
    painter = spawn('hyprflip-glass-painter', f"until [ -e '{sign}' ]; do {paint('c02020')}{paint('c82828')}done; "
                    f"{paint('20a040')}cat", '-o', 'colors-dark.background=c02020')
    time.sleep(.6); card = build([front], [painter])
    ctl('repl', 'hl.config({plugin={hyprflip={transition="slide"}}})')
    sign.touch(); time.sleep(.5); ctl('hyprflip', f'card {card} face 2')
    wait(lambda: status()['progress'] > .42, 'the slide'); comes = picture(); state = status()
    assert .42 < state['progress'] < .5, ('The picture came too late to compare', state['progress'])
    red, green, _ = comes.crop(cells(.75, .2, .94, .9)).resize((1, 1), Image.BOX).getpixel((0, 0))
    assert green > 2 * red, f'The app comes in with its old picture ({red}, {green})'
    wait(lambda: not status()['animating'], 'the end of the slide')
    passed('an app that changed out of sight comes into view up to date')
    ctl('hyprflip', f'card {card} ungroup'); time.sleep(.6)
def unload():
    """Hyprglass, or Hyprflip itself, goes in the middle of a turn."""
    second, third = others()
    for effect in ('flip', 'slide', 'fade'):
        card = build([front], [back, second], [third])
        ctl('repl', 'hl.config({plugin={hyprflip={transition="' + effect + '"}}})')
        ctl('hyprflip', f'card {card} face 2'); time.sleep(.5); assert status()['animating']
        ctl('plugin', 'unload', str(root / 'glass-hyprglass.so')); time.sleep(.3)
        wait(lambda: not status()['animating'], 'the turn without Hyprglass'); assert not status()['last_fallback']
        ctl('plugin', 'load', str(root / 'glass-hyprglass.so')); ctl('reload'); time.sleep(.6)
        ctl('hyprflip', f'card {card} face 1'); time.sleep(.5); assert status()['animating']
        ctl('plugin', 'unload', str(root / 'glass-hyprflip.so')); time.sleep(.5)
        assert {front, back, second, third} <= {w['address'] for w in windows().values()}, 'The session did not survive'
        ctl('plugin', 'load', str(root / 'glass-hyprflip.so')); ctl('reload'); time.sleep(.5)
    passed('either plugin can go in the middle of a turn')


try:
    session_windows(env)
    for source, name in ((args.plugin, 'glass-hyprflip.so'), (args.hyprglass, 'glass-hyprglass.so')):
        shutil.copy2(source, root / name)
        ctl('plugin', 'load', str(root / name))
    config_with('false', *XRAY)
    ctl('dispatch', 'hl.dsp.focus({workspace=7})')
    spawn('hyprflip-behind', "yes 'WHAT LIES BEHIND THE GLASS' | head -n 400 | paste -sd ' '; cat",
          '-o', 'colors-dark.background=e8d8c0', '-o', 'colors-dark.foreground=203060')
    bare = settled()
    front, back = see_through('front'), see_through('back')
    for part in (effects, swipe, wake, unload):
        if args.only in (None, part.__name__):
            time.sleep(1); config_with('false', *XRAY); part()
finally:
    for process in processes: process.terminate()
    config.write_text(original)
    subprocess.run(['hyprctl', 'reload'], env=env, capture_output=True, timeout=8)
print(f'{len(checks)} glass checks passed', flush=True)
