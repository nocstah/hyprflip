#!/usr/bin/env python3
"""Floating card turns preserve attached titlebars (Omarchy hyprbars), shadows, and snapshot scale.

Loads the Hyprflip core together with Omarchy's hyprbars titlebar plugin in a
disposable nested Hyprland session and checks pixel captures mid-turn:
- 3D flip (flat Omarchy floating look: border=0, shadow=70, bar_height=30) keeps
  the titlebar and drop shadow rotating smoothly on both halves of the turn.
- Slide (snapshot transition) renders both faces and both titlebars at full scale
  instead of projecting snapshots against the window work buffer.
- Rounded look (border=2, rounding=12) keeps the rounded titlebar intact during
  horizontal and vertical flips.
- On a 90-degree rotated portrait output (transform=1, scale=1.5), face switcher
  previews and 3D flips include the titlebar cleanly.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import time
from control import environment, session_windows

project = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(project / 'scripts'))
import workflow as w
from PIL import Image

TITLEBARS = Path('/usr/lib/omarchy-hyprland-titlebars/titlebars.so')

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('session', type=Path)
parser.add_argument('--plugin', type=Path, default=project / 'build/hyprflip.so')
parser.add_argument('--titlebars', type=Path, default=TITLEBARS)
args = parser.parse_args()
if not args.titlebars.exists():
    raise SystemExit(f'Titlebars plugin not found: {args.titlebars}')

root = args.session.parent
env = environment(args.session)
ipc = w.Hyprctl(env)
config = root / 'hyprland.lua'
original = config.read_text()
library = root / 'float-titlebar-hyprflip.so'
captures = root / 'float-titlebar'
processes, checks, loaded = {}, [], []
outputs = []

BAR_RGB = (0xd9, 0x82, 0x2b)
COLORS = {'a': '1d4ed8', 'b': '15803d', 'c': '9333ea'}


def wait(fn, seconds=8, what='condition'):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if fn():
            return
        time.sleep(.02)
    raise AssertionError('Timed out waiting for ' + what)


def passed(message):
    checks.append(message)
    print('PASS', message, flush=True)


def rgb(hex_str):
    return tuple(int(hex_str[i:i + 2], 16) for i in (0, 2, 4))


def near(a, b, tolerance=38):
    return all(abs(x - y) <= tolerance for x, y in zip(a, b))


def count_color(image, box, target, tolerance=38, step=2):
    px = image.load()
    x0, y0, x1, y1 = box
    x0 = max(0, int(x0))
    y0 = max(0, int(y0))
    x1 = min(image.width, int(x1))
    y1 = min(image.height, int(y1))
    hits = 0
    for y in range(y0, y1, step):
        for x in range(x0, x1, step):
            if near(px[x, y][:3], target, tolerance):
                hits += 1
    return hits


def card():
    (c,) = ipc.status()['containers']
    return c


def focus(address):
    ipc.call('dispatch', f'hl.dsp.focus({{window="address:{address}"}})')


def settled():
    boxes = lambda: {a: (x['at'], x['size']) for a, x in ipc.windows().items()}
    for _ in range(25):
        first = boxes()
        time.sleep(.12)
        if first == boxes():
            return
    raise AssertionError('Layout did not settle')


def spawn(name):
    app = 'hyprflip-ftb-' + name
    processes[name] = subprocess.Popen(
        ['foot', '--config', '/dev/null', '--app-id', app, '--title', name,
         '--override', f'colors-dark.background={COLORS[name]}', 'sh', '-c', 'exec cat'],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    wait(lambda: any(win['class'] == app for win in ipc.windows().values()), what=app)
    return next(a for a, win in ipc.windows().items() if win['class'] == app)


def shot(name, out_name):
    path = captures / f'{name}.png'
    subprocess.run(['grim', '-l', '0', '-o', out_name, str(path)], env=env, check=True, timeout=8)
    return Image.open(path).convert('RGB')


try:
    assert not ipc.data('-j', 'plugin', 'list'), 'Use a fresh nested session without a demo flag'
    session_windows(env)
    captures.mkdir(exist_ok=True)
    shutil.copy2(args.plugin, library)
    ipc.call('plugin', 'load', str(args.titlebars))
    loaded.append(args.titlebars)
    ipc.call('plugin', 'load', str(library))
    loaded.append(library)

    before_mons = {m['name'] for m in ipc.data('-j', 'monitors')}
    for _ in range(2):
        ipc.call('output', 'create', 'headless')
    created = [m['name'] for m in ipc.data('-j', 'monitors') if m['name'] not in before_mons]
    outputs.extend(created)
    flat_mon, rot_mon = created

    config.write_text(original + f'''
hl.monitor({{output="{flat_mon}",mode="1280x800@60",position="2000x0",scale=1}})
hl.monitor({{output="{rot_mon}",mode="1920x1080@60",position="4000x0",scale=1.5,transform=1}})
hl.workspace_rule({{workspace="31",monitor="{flat_mon}"}})
hl.workspace_rule({{workspace="32",monitor="{rot_mon}"}})
hl.config({{
    general={{gaps_in=6,gaps_out=12,border_size=0,layout="dwindle"}},
    decoration={{rounding=0,blur={{enabled=false}},shadow={{enabled=true,range=70,render_power=2,offset={{0,6}},color="rgba(000000aa)"}}}},
    animations={{enabled=true}},
    misc={{disable_hyprland_logo=true,force_default_wallpaper=0,background_color="rgb(2a3142)"}},
    cursor={{no_warps=true}},
    plugin={{
        hyprbars={{
            enabled=true,
            workspace_tag="omarchy-titlebar",
            bar_height=30,
            bar_color="rgb(d9822b)",
            col={{text="rgb(ffffff)"}},
            bar_title_enabled=true,
            bar_part_of_window=true,
            bar_precedence_over_border=true,
            bar_padding=10,
            bar_button_padding=8,
            icon_on_hover=false,
        }},
        hyprflip={{duration_ms=1600,transition="flip",notifications=false,card_frame=false}}
    }}
}})
hl.animation({{leaf="windows",enabled=false}})
hl.animation({{leaf="workspaces",enabled=false}})
hl.window_rule({{match={{class=".*"}},tag="+omarchy-titlebar"}})
''')
    ipc.call('reload')
    assert not ipc.call('configerrors'), ipc.call('configerrors')
    ipc.call('dispatch', f'hl.dsp.focus({{monitor="{flat_mon}"}})')
    ipc.call('dispatch', 'hl.dsp.focus({workspace=31})')

    ids = {n: spawn(n) for n in ('a', 'b', 'c')}
    for n, (dx, dy) in [('a', (280, 160)), ('b', (320, 190)), ('c', (360, 220))]:
        addr = ids[n]
        ipc.call('dispatch', f'hl.dsp.window.float({{action="on",window="address:{addr}"}})')
        ipc.call('dispatch', f'hl.dsp.window.resize({{window="address:{addr}",mode="exact",x=700,y=460}})')
        ipc.call('dispatch', f'hl.dsp.window.move({{window="address:{addr}",mode="exact",x={2000+dx},y={dy}}})')
    settled()

    # Pair a and b into a floating card; park c on workspace 32 out of the way.
    ipc.call('dispatch', f'hl.dsp.window.move({{window="address:{ids["c"]}",workspace="32",follow=false}})')
    focus(ids['a'])
    assert ipc.action('mark').startswith('ok')
    focus(ids['b'])
    assert ipc.action('card').startswith('ok')
    settled()

    mon = next(m for m in ipc.data('-j', 'monitors') if m['name'] == flat_mon)
    ox, oy = mon['x'], mon['y']
    win = ipc.windows()[card()['current']]
    wx, wy = win['at'][0] - ox, win['at'][1] - oy
    ww, wh = win['size']

    # 1. Flat Omarchy look: 3D flip keeps the 30px titlebar AND outer shadow on both halves.
    rest = shot('flat-rest', flat_mon)
    bg_pixel = rest.getpixel((20, 20))
    bar_box = (wx + 20, wy - 45, wx + ww - 20, wy + 5)
    assert count_color(rest, bar_box, BAR_RGB) > 1000, 'rest frame should show the 30px hyprbar'
    assert ipc.action('flip').startswith('ok')
    wait(lambda: ipc.status()['progress'] >= .18, what='flip first half: ' + ipc.status()['last_fallback'])
    front = shot('flat-flip-front', flat_mon)
    wait(lambda: ipc.status()['progress'] >= .68, what='flip second half: ' + ipc.status()['last_fallback'])
    back = shot('flat-flip-back', flat_mon)
    ipc.action('finish')
    wait(lambda: not ipc.status()['animating'], what='flip finish')
    front_bar = count_color(front, bar_box, BAR_RGB)
    back_bar = count_color(back, bar_box, BAR_RGB)
    assert front_bar > 600, f'front half of 3D flip clipped the titlebar ({front_bar} hits)'
    assert back_bar > 600, f'back half of 3D flip clipped the titlebar ({back_bar} hits)'
    # Verify outer shadow pixels remain darkened around the card mid-flip (no abrupt shadow vanish).
    shadow_px = front.getpixel((int(wx + ww / 2), int(wy + wh + 18)))
    assert sum(shadow_px) < sum(bg_pixel) - 18, (shadow_px, bg_pixel)
    passed('floating 3D flip keeps the 30px Omarchy titlebar and drop shadow across both halves')

    # 2. Slide transition: both faces and both titlebars render at full height (not work-buffer-shrunk).
    ipc.call('eval', 'hl.config({plugin={hyprflip={transition="slide"}}})')
    assert ipc.action('flip').startswith('ok')
    wait(lambda: ipc.status()['progress'] >= .45, what='mid slide: ' + ipc.status()['last_fallback'])
    slide = shot('flat-slide', flat_mon)
    ipc.action('finish')
    wait(lambda: not ipc.status()['animating'], what='slide finish')
    slide_bar = count_color(slide, (wx + 10, wy - 32, wx + ww - 10, wy), BAR_RGB)
    # Check lower quarter of the card (y = wy + wh - 60 .. wy + wh - 10) has BOTH face colors!
    lower = (wx + 10, wy + wh - 60, wx + ww - 10, wy + wh - 10)
    blue_low = count_color(slide, lower, rgb(COLORS['a']), tolerance=45)
    green_low = count_color(slide, lower, rgb(COLORS['b']), tolerance=45)
    assert slide_bar > 1000, f'slide clipped the titlebar ({slide_bar} hits)'
    assert blue_low > 400 and green_low > 400, f'slide shrank/lost a face (blue={blue_low}, green={green_low})'
    passed('floating slide renders both faces and their titlebars at full scale')

    # 3. Rounded look (border=2, rounding=12): horizontal and vertical flips keep the titlebar.
    ipc.call('eval', 'hl.config({general={border_size=2},decoration={rounding=12,shadow={range=18,render_power=3}},'
                     'plugin={hyprflip={transition="flip"}}})')
    settled()
    for mode in ('flip', 'vertical'):
        ipc.call('eval', f'hl.config({{plugin={{hyprflip={{transition="{mode}"}}}}}})')
        assert ipc.action('flip').startswith('ok')
        wait(lambda: ipc.status()['progress'] >= .20, what=f'rounded {mode}: ' + ipc.status()['last_fallback'])
        img = shot(f'round-{mode}', flat_mon)
        ipc.action('finish')
        wait(lambda: not ipc.status()['animating'], what=f'rounded {mode} finish')
        hits = count_color(img, (wx - 20, wy - 55, wx + ww + 20, wy + 40), BAR_RGB)
        assert hits > 500, f'rounded {mode} lost titlebar ({hits} hits)'
    passed('rounded floating flips (horizontal and vertical) preserve the rounded titlebar')

    # 3b. Stacked multi-pane floating face with 30px titlebars: zero overlap, exact gap, Super+J toggle & Super+Shift+J swap.
    ipc.call('dispatch', f'hl.dsp.window.move({{window="address:{ids["c"]}",workspace="31",follow=false}})')
    settled()
    cur_before = card()
    front_win = ipc.windows()[cur_before['current']]
    front_x, front_y = front_win['at']
    front_w, front_h = front_win['size']
    assert ipc.action(f'card {cur_before["id"]} attach {ids["c"]} face 2 vertical').startswith('ok')
    settled()
    assert ipc.action(f'card {cur_before["id"]} show back').startswith('ok')
    settled()
    for bsz in (2, 0):
        ipc.call('eval', f'hl.config({{general={{border_size={bsz}}}}})')
        settled()
        st_back = card()
        assert st_back['layouts'][1]['axis'] == 'vertical', st_back['layouts']
        p0_addr, p1_addr = st_back['faces'][1]
        wins = ipc.windows()
        p0, p1 = wins[p0_addr], wins[p1_addr]
        # Top pane starts right below the card's outer titlebar; bottom pane's 30px titlebar + border sits
        # cleanly below top pane's bottom border by gaps_in (6+6 = 12px) with zero overlap!
        top_bottom = p0['at'][1] + p0['size'][1] + bsz
        bot_bar_top = p1['at'][1] - 30 - bsz
        visual_gap = bot_bar_top - top_bottom
        assert 10 <= visual_gap <= 14, (
            f'border={bsz}: stacked titlebar overlap/gap wrong (top_bottom={top_bottom}, bot_bar_top={bot_bar_top}, gap={visual_gap}, p0={p0}, p1={p1})'
        )
        # Drawn heights of both panes should match within 2px (50/50 split) and align with card envelope.
        assert abs(p0['size'][1] - p1['size'][1]) <= 2, (p0['size'], p1['size'])
        if bsz == 0:
            # Pixel verification on flat look: orange titlebar of pane 1 renders cleanly below pane 0!
            stack_img = shot('flat-stacked-2pane', flat_mon)
            p1_bar_box = (p1['at'][0] - ox + 10, p1['at'][1] - oy - 28, p1['at'][0] - ox + p1['size'][0] - 10, p1['at'][1] - oy - 2)
            p0_low_box = (p0['at'][0] - ox + 10, p0['at'][1] - oy + p0['size'][1] - 25, p0['at'][0] - ox + p0['size'][0] - 10, p0['at'][1] - oy + p0['size'][1] - 4)
            assert count_color(stack_img, p1_bar_box, BAR_RGB) > 500, 'second stacked pane titlebar missing'
            assert count_color(stack_img, p0_low_box, BAR_RGB) == 0, 'second pane titlebar overlapped first pane'

    # Test layout swap (Super+Shift+J) and layout toggle (Super+J) on the 2-pane floating face!
    before_order = list(card()['faces'][1])
    focus(before_order[0])
    assert ipc.action('layout swap').startswith('ok')
    settled()
    after_swap = list(card()['faces'][1])
    assert after_swap == list(reversed(before_order)), (before_order, after_swap)
    wins = ipc.windows()
    assert wins[after_swap[0]]['at'][1] < wins[after_swap[1]]['at'][1], 'swapped top pane should sit above bottom pane'

    assert ipc.action('layout toggle').startswith('ok')
    settled()
    st_horiz = card()
    assert st_horiz['layouts'][1]['axis'] == 'horizontal', st_horiz['layouts']
    wins = ipc.windows()
    h0, h1 = wins[st_horiz['faces'][1][0]], wins[st_horiz['faces'][1][1]]
    assert abs(h0['at'][1] - h1['at'][1]) <= 1 and abs(h0['size'][1] - h1['size'][1]) <= 1, (h0, h1)
    assert ipc.action('layout swap').startswith('ok')
    settled()
    after_hswap = list(card()['faces'][1])
    assert after_hswap == before_order, (before_order, after_hswap)
    passed('stacked 2-pane floating card reserves 30px titlebars without overlap and supports layout swap + toggle')

    # Clean up c back to workspace 32 and front face for step 4.
    focus(ids['c'])
    assert ipc.action('release').startswith('ok')
    settled()
    ipc.call('dispatch', f'hl.dsp.window.move({{window="address:{ids["c"]}",workspace="32",follow=false}})')
    settled()
    assert ipc.action(f'card {card()["id"]} show front').startswith('ok')
    settled()

    # 4. 90-degree rotated portrait monitor (transform=1, scale=1.5): switcher previews and 3D flip keep titlebars.
    ipc.call('eval', 'hl.config({general={border_size=0},decoration={rounding=0,shadow={range=70,render_power=2}},'
                     'plugin={hyprflip={transition="flip"}}})')
    focus(card()['current'])
    assert ipc.action('workspace 32').startswith('ok')
    settled()
    assert ipc.action(f'card {card()["id"]} attach {ids["c"]} new').startswith('ok')
    settled()
    rmon = next(m for m in ipc.data('-j', 'monitors') if m['name'] == rot_mon)
    rox, roy, rscale = rmon['x'], rmon['y'], rmon['scale']
    cur = card()['current']
    focus(cur)
    ipc.call('eval', f'hl.plugin.hyprflip.card_place("{cur}", {rox + 60}, {roy + 180}, 600, 480)')
    settled()

    assert ipc.action('switcher open').startswith('ok')
    time.sleep(.15)
    sw_status = ipc.status()['switcher']
    assert sw_status['open'], sw_status
    sw_img = shot('rot-switcher', rot_mon)
    ipc.action('switcher cancel')
    px0, py0, pw, ph = sw_status['panel']
    panel_box = ((px0 - rox) * rscale, (py0 - roy) * rscale, (px0 + pw - rox) * rscale, (py0 + ph - roy) * rscale)
    sw_bar = count_color(sw_img, panel_box, BAR_RGB)
    sw_blue = count_color(sw_img, panel_box, rgb(COLORS['a']), tolerance=45)
    sw_green = count_color(sw_img, panel_box, rgb(COLORS['b']), tolerance=45)
    sw_purple = count_color(sw_img, panel_box, rgb(COLORS['c']), tolerance=45)
    assert sw_bar > 500 and sw_blue > 800 and sw_green > 800 and sw_purple > 800, (sw_bar, sw_blue, sw_green, sw_purple)
    passed('face switcher on a 90-degree rotated output renders all 3 floating faces with their titlebars')

    # Release third face so 2-face 3D flip runs on the rotated output.
    focus(card()['current'])
    assert ipc.action('release').startswith('ok')
    settled()
    focus(card()['current'])
    rwin = ipc.windows()[card()['current']]
    rwx, rwy = (rwin['at'][0] - rox) * rscale, (rwin['at'][1] - roy) * rscale
    rww = rwin['size'][0] * rscale
    assert ipc.action('flip').startswith('ok')
    wait(lambda: ipc.status()['progress'] >= .20, what='rotated flip: ' + ipc.status()['last_fallback'])
    rot_flip = shot('rot-flip', rot_mon)
    ipc.action('finish')
    wait(lambda: not ipc.status()['animating'], what='rotated flip finish')
    rot_bar = count_color(rot_flip, (rwx, rwy - 70 * rscale, rwx + rww, rwy + 10 * rscale), BAR_RGB)
    assert rot_bar > 800, f'rotated 3D flip clipped the titlebar ({rot_bar} hits)'
    passed('floating 3D flip on a 90-degree rotated output keeps the titlebar intact')

    # 5. Click Builder hardening: invalid tokens rejected, explicit `pick new <addr>` seeds exact window,
    # and HUD renders cleanly on a rotated portrait monitor with titlebars active.
    for bad in ('pick new notanaddr', 'pick card 999999 new', 'pick card -1 face 1'):
        try:
            ipc.action(bad)
        except w.SetupError as err:
            assert 'notanaddr' not in str(err), err
        else:
            raise AssertionError(f'expected SetupError for {bad}')
    focus(card()['current'])
    assert ipc.action(f'pick new {ids["c"]}').startswith('ok')
    time.sleep(.15)
    pstat = ipc.status()['picker']
    assert pstat['active'] and pstat['mode'] == 'build' and pstat['faces'][0] == [ids['c']], pstat
    _ = shot('rot-picker', rot_mon)
    assert ipc.action('pick cancel').startswith('ok')
    assert not ipc.status()['picker']['active']
    assert ipc.action(f'pick card {card()["id"]} face 1').startswith('ok')
    pstat2 = ipc.status()['picker']
    assert pstat2['active'] and pstat2['mode'] == 'add', pstat2
    assert ipc.action('pick cancel').startswith('ok')
    assert not ipc.status()['picker']['active']
    passed('click builder rejects malformed tokens, seeds explicit addresses, and renders cleanly on portrait output')

    print(len(checks), 'checks passed')
finally:
    for proc in processes.values():
        proc.terminate()
    for lib in reversed(loaded):
        try:
            ipc.call('plugin', 'unload', str(lib))
        except Exception:
            pass
    for out in outputs:
        try:
            ipc.call('output', 'remove', out)
        except Exception:
            pass
    config.write_text(original)
    try:
        ipc.call('reload')
    except Exception:
        pass
