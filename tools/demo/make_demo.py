"""Builds a simulated ScreenCap session to demo the polish step.

1. writes a mock "settings app" as a KairoFrame project (4K, no cursor), timed
   to the interaction below, which KairoFrame renders as the screen video;
2. writes session.json / events.jsonl / video_index.csv the way ScreenCap
   records them (mouse path, clicks, typing, UI element rects).

usage: python make_demo.py <out_dir>   (then render <out_dir>/mock with kairoframe; see README.md)
"""
import json
import math
import os
import random
import sys

OUT = sys.argv[1]
FPS = 30
DUR = 21.5
S = 2  # logical 1920x1080 UI drawn at 3840x2160

# ---------------------------------------------------------------- script
CLICKS = {  # name: (time, logical rect l,t,r,b)
    "account": (2.0, (24, 164, 276, 216)),
    "name":    (3.6, (340, 200, 1000, 256)),
    "toggle":  (6.8, (940, 425, 1000, 457)),
    "export":  (11.8, (340, 520, 560, 576)),
    "ok":      (19.2, (1100, 570, 1220, 620)),
}
TYPED = "Jordan Lee"
TYPE_START, TYPE_STEP = 4.1, 0.19
PROGRESS = (12.0, 18.0)
DIALOG = (18.0, 19.25)

def center(r):
    return ((r[0] + r[2]) / 2, (r[1] + r[3]) / 2)

# ---------------------------------------------------------------- mock app
html = r"""<!doctype html><html><head><meta charset="utf-8"><style>
html,body{margin:0;background:#000}
#app{position:absolute;left:0;top:0;width:1920px;height:1080px;transform:scale(2);transform-origin:0 0;
 background:#eef2f7;font-family:"Segoe UI",Arial,sans-serif;color:#0f172a;overflow:hidden}
.bar{position:absolute;left:0;top:0;right:0;height:48px;background:#1f2937;color:#fff;font-size:20px;line-height:48px;padding-left:24px}
.side{position:absolute;left:0;top:48px;width:300px;bottom:0;background:#f8fafc;border-right:1px solid #e2e8f0}
.item{position:absolute;left:24px;width:252px;height:52px;border-radius:10px;font-size:22px;line-height:52px;padding-left:18px;box-sizing:border-box;color:#334155}
.item.sel{background:#dbeafe;color:#1d4ed8;font-weight:600}
.main{position:absolute;left:340px;top:48px;right:40px;bottom:0}
h2{position:absolute;left:0;top:20px;margin:0;font-size:36px;font-weight:600}
.lbl{position:absolute;left:0;font-size:20px;color:#475569}
.input{position:absolute;left:0;width:660px;height:56px;border:2px solid #cbd5e1;border-radius:10px;background:#fff;
 font-size:24px;line-height:52px;padding-left:16px;box-sizing:border-box}
.input.focus{border-color:#3b82f6;box-shadow:0 0 0 4px rgba(59,130,246,.25)}
.tg{position:absolute;left:600px;width:60px;height:32px;border-radius:16px;background:#cbd5e1}
.knob{position:absolute;top:3px;left:3px;width:26px;height:26px;border-radius:13px;background:#fff;box-shadow:0 1px 3px rgba(0,0,0,.3)}
.btn{position:absolute;height:56px;border-radius:10px;background:#2563eb;color:#fff;font-size:22px;line-height:56px;text-align:center;font-weight:600}
.prog{position:absolute;left:0;top:562px;width:660px;height:14px;border-radius:7px;background:#e2e8f0;overflow:hidden}
.fill{height:100%;width:0;background:#22c55e}
.ptxt{position:absolute;left:0;top:586px;font-size:20px;color:#475569}
.text{position:absolute;left:0;font-size:22px;color:#475569}
.shade{position:absolute;inset:0;background:rgba(15,23,42,.35)}
.dlg{position:absolute;left:660px;top:380px;width:600px;height:260px;background:#fff;border-radius:16px;box-shadow:0 20px 60px rgba(0,0,0,.3)}
</style></head><body>
<div id="root" data-composition-id="main" data-start="0" data-width="3840" data-height="2160" data-duration="%DUR%" data-fps="30" data-no-timeline>
<div id="app">
  <div class="bar">Acme Console &mdash; Settings</div>
  <div class="side">
    <div class="item" id="i0" style="top:52px">General</div>
    <div class="item" id="i1" style="top:116px">Account</div>
    <div class="item" style="top:180px">Notifications</div>
    <div class="item" style="top:244px">Privacy</div>
    <div class="item" style="top:308px">Data &amp; export</div>
  </div>
  <div class="main">
    <div id="general">
      <h2>General</h2>
      <div class="text" style="top:122px">Language: English (United States)</div>
      <div class="text" style="top:172px">Theme: Light</div>
      <div class="text" style="top:222px">Start page: Dashboard</div>
    </div>
    <div id="account" style="opacity:0">
      <h2>Account</h2>
      <div class="lbl" style="top:122px">Display name</div>
      <div class="input" id="name" style="top:152px"></div>
      <div class="lbl" style="top:242px">Email</div>
      <div class="input" style="top:272px">jordan@example.com</div>
      <div class="lbl" style="top:382px;font-size:22px;color:#0f172a">Email notifications</div>
      <div class="tg" id="tg" style="top:377px"><div class="knob" id="knob"></div></div>
      <div class="btn" id="exp" style="left:0;top:472px;width:220px">Export data</div>
      <div class="prog" id="prog" style="opacity:0"><div class="fill" id="fill"></div></div>
      <div class="ptxt" id="ptxt" style="opacity:0"></div>
    </div>
  </div>
  <div id="dialog" style="opacity:0">
    <div class="shade"></div>
    <div class="dlg">
      <div style="position:absolute;left:32px;top:28px;font-size:30px;font-weight:600">Export complete</div>
      <div style="position:absolute;left:32px;top:92px;font-size:22px;color:#475569">Your data is ready in Downloads.</div>
      <div class="btn" id="ok" style="left:440px;top:190px;width:120px;height:50px;line-height:50px">OK</div>
    </div>
  </div>
</div>
</div>
<script>
var C=%CLICKS%, TY=%TYPED%, TS=%TS%, TSTEP=%TSTEP%, P=%PROG%, DG=%DIALOG%;
function cl(x){return Math.max(0,Math.min(1,x));}
function $(i){return document.getElementById(i);}
function press(el,t,tc){var u=t-tc; el.style.transform=(u>=0&&u<0.12)?'scale(0.96)':'none';}
function seek(t){
  var acc=t>=C.account;
  $('i0').className='item'+(acc?'':' sel'); $('i1').className='item'+(acc?' sel':'');
  var a=cl((t-C.account)/0.2); $('account').style.opacity=a; $('general').style.opacity=1-a;
  $('name').className='input'+(t>=C.name&&t<C.toggle?' focus':'');
  var n=t>=TS?Math.min(TY.length,Math.floor((t-TS)/TSTEP)+1):0; $('name').textContent=TY.slice(0,n);
  var k=cl((t-C.toggle)/0.2); $('knob').style.left=(3+28*k)+'px';
  $('tg').style.background=k>0.5?'#2563eb':'#cbd5e1';
  press($('exp'),t,C.export); press($('ok'),t,C.ok);
  var vis=t>=C.export&&t<P[1]+0.05; $('prog').style.opacity=vis?1:0; $('ptxt').style.opacity=vis?1:0;
  var p=cl((t-P[0])/(P[1]-P[0])); $('fill').style.width=(p*100)+'%';
  $('ptxt').textContent=p<1?('Exporting… '+Math.round(p*100)+'%'):'Done';
  var d=t>=DG[0]&&t<DG[1]?cl((t-DG[0])/0.2):0; $('dialog').style.opacity=d;
}
(window.__mvOnSeek=window.__mvOnSeek||[]).push(seek); seek(0);
</script></body></html>"""
html = (html.replace("%DUR%", str(DUR))
        .replace("%CLICKS%", json.dumps({k: v[0] for k, v in CLICKS.items()}))
        .replace("%TYPED%", json.dumps(TYPED)).replace("%TS%", str(TYPE_START))
        .replace("%TSTEP%", str(TYPE_STEP)).replace("%PROG%", json.dumps(list(PROGRESS)))
        .replace("%DIALOG%", json.dumps(list(DIALOG))))
os.makedirs(os.path.join(OUT, "mock"), exist_ok=True)
open(os.path.join(OUT, "mock", "index.html"), "w", encoding="utf-8").write(html)

# ---------------------------------------------------------------- session
sess = os.path.join(OUT, "session_demo")
for d in ("video", "audio", "clicks", "cursors"):
    os.makedirs(os.path.join(sess, d), exist_ok=True)
json.dump({"format": "screencap-session", "version": 1, "config": {"video_fps": FPS},
           "monitors": [{"display": 1, "recorded": True, "rect": [0, 0, 3840, 2160], "width": 3840,
                         "height": 2160, "primary": True, "dpi": 192}]},
          open(os.path.join(sess, "session.json"), "w"), indent=1)
open(os.path.join(sess, "cursors.jsonl"), "w").close()

# Mouse path: eased moves with a slight arc and hand jitter, sampled at 125 Hz.
random.seed(7)
WAY = [  # (start moving, arrive, target logical xy)
    (1.0, 1.95, center(CLICKS["account"][1])),
    (2.6, 3.55, (690, 228)),
    (6.2, 6.75, center(CLICKS["toggle"][1])),
    (11.0, 11.75, center(CLICKS["export"][1])),
    (18.4, 19.15, center(CLICKS["ok"][1])),
    (19.6, 20.6, (1880, 20)),  # off to the control panel to press "结束"
]
pos = (1700.0, 900.0)
moves = []
t = 0.3
segs = []
for a, b, tgt in WAY:
    segs.append((a, b, pos, tgt))
    pos = tgt
def at(tt):
    p = (1700.0, 900.0)
    for a, b, p0, p1 in segs:
        if tt < a:
            return p
        if tt <= b:
            u = (tt - a) / (b - a)
            e = u * u * (3 - 2 * u)
            dx, dy = p1[0] - p0[0], p1[1] - p0[1]
            arc = math.sin(math.pi * u) * 0.08
            return (p0[0] + dx * e - dy * arc, p0[1] + dy * e + dx * arc)
        p = p1
    return p
last = None
while t < DUR - 0.2:
    x, y = at(t)
    moving = any(a <= t <= b for a, b, _, _ in segs)
    if moving:
        x += random.uniform(-1.2, 1.2)
        y += random.uniform(-1.2, 1.2)
    p = (round(x * S), round(y * S))
    if p != last:
        moves.append((t, p))
        last = p
    t += 0.008

ev = []
eid = 0
def add(t, typ, **kw):
    global eid
    d = {"id": eid, "t_us": int(t * 1e6), "type": typ}
    d.update(kw)
    ev.append(d)
    eid += 1
    return eid - 1
add(0, "session_start", display=1, monitor_rect=[0, 0, 3840, 2160])
add(0, "record_start", reason="start", segment=1, fps=FPS)
for t, p in moves:
    add(t, "move", x=p[0], y=p[1])
for name, (tc, r) in CLICKS.items():
    x, y = [round(v * S) for v in at(tc)]
    did = add(tc, "down", button="left", x=x, y=y, mx=x, my=y, on_recorded_monitor=True, buttons=["left"])
    add(tc + 0.09, "up", button="left", x=x, y=y, mx=x, my=y, on_recorded_monitor=True, buttons=[])
    rect = [r[0] * S, r[1] * S, r[2] * S, r[3] * S]
    add(tc + 0.01, "element", uia={"event_id": did, "x": x, "y": y, "element": {"name": name, "rect": rect}})
for i in range(len(TYPED)):
    tk = TYPE_START + i * TYPE_STEP
    add(tk, "key_down")
    add(tk + 0.07, "key_up")
    if i == 0:
        r = CLICKS["name"][1]
        add(tk + 0.01, "focus", uia={"element": {"name": "Display name", "rect": [r[0] * S, r[1] * S, r[2] * S, r[3] * S]}})
ev.sort(key=lambda d: d["t_us"])
with open(os.path.join(sess, "events.jsonl"), "w", encoding="utf-8") as f:
    for d in ev:
        f.write(json.dumps(d) + "\n")

# video_index.csv: which frames differ from the previous one (the cursor is not in the video).
changes = [(2.0, 2.25), (3.6, 3.65), (6.8, 7.05), (11.8, 18.1), (18.0, 18.25), (19.2, 19.35)]
changes += [(TYPE_START + i * TYPE_STEP, TYPE_START + i * TYPE_STEP + 0.04) for i in range(len(TYPED))]
with open(os.path.join(sess, "video_index.csv"), "w") as f:
    f.write("t_us,segment,file,video_frame,pts_us,changed,present_t_us,dropped\n")
    for i in range(int(DUR * FPS)):
        tt = i / FPS
        ch = 1 if i == 0 or any(a <= tt <= b + 1 / FPS for a, b in changes) else 0
        us = int(round(tt * 1e6))
        f.write(f"{us},1,video/rec_0001.mp4,{i},{us},{ch},{us},\n")
print("ok", len(moves), "mouse samples,", eid, "events")
