#!/usr/bin/env python3
"""Everlasting Summer -> 3DS bytecode compiler.

Reads the game's .rpyc files (never executing them), resolves resources,
images, characters and transitions, and writes a compact `script.bin`
for the C engine plus `assets.json` (list of files the engine needs).

Usage: compile.py <game_dir> <out_dir>
"""
import ast
import glob
import json
import os
import re
import struct
import sys
import zlib
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpa  # noqa: E402
import rpyc  # noqa: E402

# Adult CG branches (`if persistent.hentai:`) are always compiled out, as in the Steam release.

# ---------------------------------------------------------------- opcodes
# keep in sync with engine/source/script.h
OP = {name: i for i, name in enumerate("""
NOP SAY SCENE SHOW SHOW_ATTR HIDE WITH PLAY STOP PAUSE WINDOW NVL_CLEAR
MENU JUMP CALL RET JZ SET TIMEOFDAY SPRITETIME CHAPTER MODE UNSUPPORTED
VOLUME NOTIFY END
MAP_DISABLE_ALL MAP_ENABLE_ALL MAP_SET_ZONE MAP_RESET_ZONE MAP_ENABLE_EMPTY
MAP_RESET_CURRENT MAP_DISABLE_CURRENT MAP_SET_CHIBI MAP_SHOW CARDS CREDITS CARDS_SETUP MOVIE
""".split())}
EX = {name: i for i, name in enumerate("""
END INT VAR NOT AND OR EQ NE LT LE GT GE ADD SUB MUL DIV MOD NEG
""".split())}
IMG_FILES, IMG_SOLID, IMG_ANIM, IMG_NONE, IMG_SNOW, IMG_ATL, IMG_TEXT = range(7)

# ATL subset (keep in sync with engine/source/scene.c)
ATL_WARP = {"None": 0, "linear": 1, "ease": 2, "easein": 3, "easeout": 4, "pause": 5}
AP_XPOS, AP_YPOS, AP_XANCHOR, AP_YANCHOR, AP_ZOOM, AP_ALPHA = range(6)
KEEP = -0x7FFFFFFF  # "keep previous position" marker
ENDINGS = ["main_good", "main_bad", "un_good", "un_bad", "us_good", "us_bad", "dv_good",
           "dv_bad", "sl_good", "sl_bad", "mi", "uv_city", "uv_unknown_fucken_shit"]


def strhash(v):
    """Stable int id for a string value (string variables are compared by id)."""
    return zlib.crc32(str(v).encode("utf-8")) & 0x7FFFFFFF


def persistent_name(n):
    """persistent.endings["x"] -> 'persistent.endings.x' (or None)."""
    if isinstance(n, ast.Subscript) and isinstance(n.slice, ast.Constant) \
            and isinstance(n.slice.value, str) and ast.unparse(n.value) == "persistent.endings":
        return "persistent.endings." + n.slice.value
    return None


# card minigame (keep in sync with engine/source/cards.h)
CARD_STATES = ["init", "rival_select", "me_defend_1", "me_defend_2", "rival_get", "me_select_1",
               "me_select_2", "rival_defend", "me_get", "results", "win", "draw", "fail"]
CARD_RIVALS = {"CardGameRivalUn": 0, "CardGameRivalUs": 1, "CardGameRivalDv": 2}
CARD_SUITS = ["2ch", "ussr", "utan", "uvao"]
AVATAR_EMO0 = {"un": "emo02", "us": "emo02", "dv": "emo6", "sl": "emo05"}  # mood 0

TIMES = {"day": 0, "sunset": 1, "night": 2, "prolog": 3, "prologue": 3}

LOOP_CHANNELS = {"music", "ambience", "sound_loop", "sound_loop2", "sound_loop3"}

# positions: (xpos, xanchor, ypos, yanchor) in 1/1000
POSITIONS = {
    "center": (500, 500, 1000, 1000),
    "left": (0, 0, 1000, 1000),
    "right": (1000, 1000, 1000, 1000),
    "truecenter": (500, 500, 500, 500),
    "topleft": (0, 0, 0, 0),
    "topright": (1000, 1000, 0, 0),
    "offscreenleft": (0, 1000, 1000, 1000),
    "offscreenright": (1000, 0, 1000, 1000),
}


class Warn:
    def __init__(self):
        self.c = Counter()
        self.examples = {}

    def __call__(self, kind, detail=""):
        self.c[kind] += 1
        self.examples.setdefault(kind, detail)


warn = Warn()


# ---------------------------------------------------------------- mini evaluator
class Env(dict):
    pass


class Unknown(Exception):
    pass


class Call:
    """Result of calling an unknown-but-whitelisted constructor."""

    def __init__(self, fn, args, kw):
        self.fn, self.args, self.kw = fn, args, kw

    def __repr__(self):
        return f"{self.fn}{tuple(self.args)}"


CTORS = {
    "Dissolve", "Fade", "ImageDissolve", "MoveTransition", "Pixellate",
    "ConditionSwitch", "im.Composite", "im.MatrixColor", "im.matrix.tint",
    "im.Sepia", "im.Grayscale", "im.Alpha", "im.Scale", "get_image", "Solid",
    "Animation", "ParameterizedText", "Snow", "LiveComposite", "Image",
    "im.matrix.saturation", "im.matrix.brightness", "im.FactorScale", "im.Crop",
}


def dotted(node):
    if isinstance(node, ast.Name):
        return node.id
    if isinstance(node, ast.Attribute):
        return dotted(node.value) + "." + node.attr
    raise Unknown(ast.dump(node))


def ev(node, env):
    if isinstance(node, ast.Constant):
        return node.value
    if isinstance(node, (ast.Tuple, ast.List)):
        return [ev(e, env) for e in node.elts]
    if isinstance(node, ast.Dict):
        return {ev(k, env): ev(v, env) for k, v in zip(node.keys, node.values)}
    if isinstance(node, (ast.Name, ast.Attribute)):
        name = dotted(node)
        if name.startswith("store."):
            name = name[6:]
        if name in env:
            return env[name]
        if name in ("True", "False", "None"):
            return {"True": True, "False": False, "None": None}[name]
        raise Unknown(name)
    if isinstance(node, ast.Subscript):
        base = ev(node.value, env)
        key = ev(node.slice, env)
        try:
            return base[key]
        except Exception:
            raise Unknown(f"subscript {key}")
    if isinstance(node, ast.BinOp):
        a, b = ev(node.left, env), ev(node.right, env)
        if isinstance(node.op, ast.Add):
            return a + b
        if isinstance(node.op, ast.Mult):
            return a * b
        if isinstance(node.op, ast.Sub):
            return a - b
        if isinstance(node.op, ast.Div):
            return a / b
        if isinstance(node.op, ast.Mod) and isinstance(a, str):
            return a % b
        raise Unknown("binop")
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.USub):
        return -ev(node.operand, env)
    if isinstance(node, ast.Call):
        fn = dotted(node.func)
        if fn not in CTORS:
            raise Unknown("call " + fn)
        args = [ev(a, env) for a in node.args]
        kw = {k.arg: ev(k.value, env) for k in node.keywords if k.arg}
        return Call(fn, args, kw)
    raise Unknown(type(node).__name__)


def parse_py(src):
    src = str(src)
    try:
        return ast.parse(src.strip() + "\n")
    except SyntaxError:
        # python2-isms: u'' is fine in py3; try stripping print statements etc.
        return None


def run_assignments(src, env):
    """Execute only simple top-level assignments of a python block."""
    tree = parse_py(src)
    if tree is None:
        return
    for st in tree.body:
        if isinstance(st, ast.Assign) and len(st.targets) == 1:
            try:
                val = ev(st.value, env)
            except Unknown:
                continue
            assign(st.targets[0], val, env)


def assign(target, val, env):
    try:
        if isinstance(target, (ast.Name, ast.Attribute)):
            name = dotted(target)
            if name.startswith("store."):
                name = name[6:]
            env[name] = val
        elif isinstance(target, ast.Subscript):
            base = ev(target.value, env)
            base[ev(target.slice, env)] = val
    except Unknown:
        pass


# ---------------------------------------------------------------- string table
class Strings:
    def __init__(self):
        self.idx = {}
        self.list = []

    def __call__(self, s):
        if s is None:
            return -1
        s = str(s)
        if s not in self.idx:
            self.idx[s] = len(self.list)
            self.list.append(s)
        return self.idx[s]


# ---------------------------------------------------------------- compiler
class Compiler:
    def __init__(self, game):
        self.game = game
        self.S = Strings()
        self.code = []
        self.init_code = []
        self.labels = {}
        self.fixups = []  # (code_list, position, label_name)
        self.vars = {}
        self.var_init = {}
        self.exprs = []
        self.images = []  # dicts
        self.image_index = {}  # name tuple -> idx
        self.chars = []  # (key, name, colors[4], kind)
        self.char_index = {}
        self.transitions = []  # (name, kind, t1, t2, t3, color)
        self.trans_index = {}
        self.assets = set()
        self.env = Env()
        self.atl_progs = []
        self.debug_pcs = {}
        self.say_pcs = []   # anchors for loading saves across script versions
        self.ptext = {}     # ParameterizedText images: name -> (style, size)
        self.str_vars = {}  # string variables seen in the scenario (russian value preferred)
        self.atl_index = {}
        for e in ENDINGS:
            self.var("persistent.endings." + e)
        self.var_init[self.var("VISIBLE")] = 1
        self.var_init[self.var("INVISIBLE")] = 0

    # ---------- loading
    def load_all(self):
        g = self.game
        self.globals_files = [os.path.join(g, f) for f in (
            "globals.rpyc", "pyclasses.rpyc", "media.rpyc", "resources.rpyc",
            "sprites.rpyc", "script.rpyc", "screens.rpyc", "options.rpyc")]
        self.tl_file = os.path.join(g, "tl", "None", "translation.rpyc")
        self.scenario_files = sorted(glob.glob(os.path.join(g, "scenario", "*.rpyc")))

    def collect_env(self):
        env = self.env
        env.update({"colors": {}, "names": {}, "music_list": {}, "names_list": [],
                    "translation_new": {}})
        # russian UI/name strings
        for s in rpyc.walk(rpyc.load(self.tl_file)):
            if type(s).__name__ == "Python":
                run_assignments(s.code, env)
        env["translation_new"] = env.get("translation_ru", {})
        for f in self.globals_files:
            for s in rpyc.walk(rpyc.load(f)):
                n = type(s).__name__
                if n in ("Python", "EarlyPython"):
                    run_assignments(s.code, env)
                elif n == "Define":
                    try:
                        val = ev(ast.parse(str(s.code).strip(), mode="eval").body, env)
                        env[s.varname] = val
                    except (Unknown, SyntaxError):
                        pass

        # definitions made at runtime inside scenario labels (zhenya.rpy, day4 mine)
        dyn = re.compile(r"^\s*(colors|names|music_list)\[|^\s*mine_map\s*=|^\s*style\.\w+(\.\w+)?\s*=", re.M)
        for f in self.scenario_files:
            for s in rpyc.walk(rpyc.load(f)):
                if type(s).__name__ == "Python" and dyn.search(str(s.code)):
                    run_assignments(str(s.code), env)

    # ---------- transitions
    def transition(self, name):
        name = str(name).strip()
        if name in ("None", ""):
            return -1
        if name in self.trans_index:
            return self.trans_index[name]
        v = self.env.get(name)
        builtin = {
            "dissolve": Call("Dissolve", [0.5], {}),
            "fade": Call("Fade", [0.5, 0, 0.5], {}),
            "vpunch": "vpunch", "hpunch": "hpunch",
            "pixellate": Call("Dissolve", [1.0], {}),
            "move": Call("Dissolve", [0.5], {}),
            "ease": Call("Dissolve", [0.5], {}),
            "complexdissolve": Call("Dissolve", [1.0], {}),
            "dissolve_fast": Call("Dissolve", [0.25], {}),
        }
        if v is None:
            v = builtin.get(name)
        rec = None
        if isinstance(v, Call) and v.fn in ("Dissolve", "ImageDissolve"):
            t = v.args[0] if v.args and isinstance(v.args[0], (int, float)) else v.args[1] if len(v.args) > 1 else 1.0
            rec = (0, float(t), 0, 0, 0)
        elif isinstance(v, Call) and v.fn == "Fade":
            a = (list(v.args) + [0, 0, 0])[:3]
            col = v.kw.get("color", "#000")
            rec = (1, float(a[0]), float(a[1]), float(a[2]), parse_color(col))
        elif v in ("vpunch", "hpunch"):
            rec = (2 if v == "vpunch" else 3, 0.5, 0, 0, 0)
        else:
            warn("transition-unknown", name)
            rec = (0, 0.5, 0, 0, 0)
        idx = len(self.transitions)
        self.transitions.append((name,) + rec)
        self.trans_index[name] = idx
        return idx

    # ---------- characters
    def character(self, who):
        if who is None:
            who = "narrator"
        if who in self.char_index:
            return self.char_index[who]
        names, colors = self.env["names"], self.env["colors"]
        kind = 0  # normal
        if who == "narrator":
            name, kind = None, 1
        elif who == "th":
            name, kind = None, 2
        elif who in names:
            name = names[who]
        elif who.startswith(("'", '"', "u'", 'u"')):
            name = ast.literal_eval(who.lstrip("u"))
        else:
            warn("character-unknown", who)
            name = who
        col = colors.get(who, {})
        packed = []
        for t in ("day", "sunset", "night", "prolog"):
            c = col.get(t, (255, 255, 255, 255))
            packed.append((c[0] << 24) | (c[1] << 16) | (c[2] << 8) | 255)
        idx = len(self.chars)
        self.chars.append((who, name, packed, kind))
        self.char_index[who] = idx
        return idx

    # ---------- images
    def collect_images(self):
        files = self.globals_files + self.scenario_files
        for f in files:
            for s in rpyc.walk(rpyc.load(f)):
                if type(s).__name__ == "Image":
                    self.define_image(tuple(s.imgname), s)

    def add_image(self, name, rec):
        rec["name"] = " ".join(name)
        if name in self.image_index:
            self.images[self.image_index[name]] = rec
            return self.image_index[name]
        self.image_index[name] = len(self.images)
        self.images.append(rec)
        return self.image_index[name]

    def asset(self, path):
        path = path.lstrip("/")
        if not path.startswith(("images/", "sound/", "zhenya/")):
            path = "images/" + path
        self.assets.add(path)
        return path

    def image_from_value(self, v, depth=0):
        """Turn an evaluated image expression into an image record."""
        if isinstance(v, str):
            if v.startswith("#"):
                return {"kind": IMG_SOLID, "color": parse_color(v)}
            if "." in v.rsplit("/", 1)[-1]:
                return {"kind": IMG_FILES, "w": 0, "h": 0,
                        "layers": [(self.asset(v), 0, 0)], "tint": [0xFFFFFF] * 4}
            # reference to another image by name
            ref = tuple(v.split())
            return {"kind": "ref", "ref": ref}
        if isinstance(v, Call):
            fn = v.fn
            if fn == "get_image":
                return self.image_from_value("images/" + v.args[0])
            if fn == "Solid":
                return {"kind": IMG_SOLID, "color": parse_color(v.args[0])}
            if fn == "im.Composite":
                size = v.args[0]
                layers = []
                rest = v.args[1:]
                for i in range(0, len(rest) - 1, 2):
                    pos, img = rest[i], rest[i + 1]
                    sub = self.image_from_value(img)
                    if sub.get("kind") != IMG_FILES:
                        raise Unknown("composite of non-file")
                    for p, x, y in sub["layers"]:
                        layers.append((p, x + pos[0], y + pos[1]))
                return {"kind": IMG_FILES, "w": size[0], "h": size[1], "layers": layers,
                        "tint": [0xFFFFFF] * 4}
            if fn == "im.MatrixColor":
                base = self.image_from_value(v.args[0])
                m = v.args[1]
                if isinstance(m, Call) and m.fn == "im.matrix.tint" and base.get("kind") == IMG_FILES:
                    t = pack_tint(*m.args[:3])
                    base["tint"] = [t] * 4
                    return base
                raise Unknown("matrixcolor")
            if fn in ("im.Sepia", "im.Grayscale"):
                base = self.image_from_value(v.args[0])
                if base.get("kind") == IMG_FILES:
                    t = pack_tint(1.0, 0.85, 0.65) if fn == "im.Sepia" else pack_tint(0.8, 0.8, 0.8)
                    base["tint"] = [t] * 4
                    base["gray"] = 1
                return base
            if fn == "ConditionSwitch":
                # only persistent.sprite_time switches are supported
                branches = {}
                default = None
                a = v.args
                for i in range(0, len(a) - 1, 2):
                    cond, img = a[i], a[i + 1]
                    rec = self.image_from_value(img)
                    m = re.match(r"persistent\.sprite_time\s*==\s*['\"](\w+)['\"]", str(cond))
                    if m:
                        branches[m.group(1)] = rec
                    elif cond is True or str(cond) == "True":
                        default = rec
                    else:
                        raise Unknown("condswitch " + str(cond))
                if default is None or default.get("kind") != IMG_FILES:
                    raise Unknown("condswitch default")
                rec = dict(default)
                tint = list(default["tint"])
                for t, br in branches.items():
                    if br.get("kind") != IMG_FILES or br["layers"] != default["layers"]:
                        raise Unknown("condswitch layers differ")
                    tint[TIMES[t]] = br["tint"][0]
                rec["tint"] = tint
                return rec
            if fn == "Animation":
                frames = []
                a = v.args
                for i in range(0, len(a), 2):
                    dur = a[i + 1] if i + 1 < len(a) else 0.15
                    frames.append((self.image_from_value(a[i]), dur))
                return {"kind": IMG_ANIM, "frames": frames, "repeat": 1}
        raise Unknown(repr(v)[:80])

    def define_image(self, name, s):
        try:
            if s.code is not None and str(s.code).strip().startswith("Snow("):
                # particle snow (epilogue): engine-side procedural, density by name
                rec = {"kind": IMG_SNOW, "color": 2 if "heavy" in " ".join(name) else 1}
            elif s.code is not None and re.search(r'im\.Map\("([^"]+)"', str(s.code)):
                # im.Map(..) colour curves: approximate with the base picture (+ sepia if wrapped)
                rec = self.image_from_value(re.search(r'im\.Map\("([^"]+)"', str(s.code)).group(1))
                if "im.Sepia" in str(s.code) and rec.get("kind") == IMG_FILES:
                    rec["tint"] = [pack_tint(1.0, 0.85, 0.65)] * 4
                    rec["gray"] = 1
            elif s.code is not None and str(s.code).strip().startswith("ParameterizedText("):
                v = ev(ast.parse(str(s.code).strip(), mode="eval").body, self.env)
                self.ptext[name[0]] = (str(v.kw.get("style", name[0])), int(v.kw.get("size", 30)))
                rec = {"kind": IMG_NONE}
            elif s.code is None:
                rec = self.image_from_atl(s.atl)
            else:
                v = ev(ast.parse(str(s.code).strip(), mode="eval").body, self.env)
                rec = self.image_from_value(v)
        except (Unknown, SyntaxError, IndexError, TypeError) as e:
            warn("image-unsupported", f"{' '.join(name)}: {e}")
            rec = {"kind": IMG_NONE}
        self.add_image(name, rec)

    # ---------- ATL (motion) -> engine keyframe programs
    @staticmethod
    def atl_props(prop, v):
        """property value -> [(prop_id, is_px, value)] (fractions in 1/10000)."""
        def enc(pid, x):
            if pid in (AP_ZOOM, AP_ALPHA) or isinstance(x, float):
                return (pid, 0, int(round(float(x) * 10000)))
            return (pid, 1, int(x))
        pair = {"pos": (AP_XPOS, AP_YPOS), "anchor": (AP_XANCHOR, AP_YANCHOR)}
        one = {"xpos": AP_XPOS, "ypos": AP_YPOS, "xanchor": AP_XANCHOR, "yanchor": AP_YANCHOR,
               "zoom": AP_ZOOM, "alpha": AP_ALPHA}
        if prop in pair:
            return [enc(pair[prop][0], v[0]), enc(pair[prop][1], v[1])]
        if prop in one:
            return [enc(one[prop], v)]
        if prop == "xalign":
            return [enc(AP_XPOS, float(v)), enc(AP_XANCHOR, float(v))]
        if prop == "yalign":
            return [enc(AP_YPOS, float(v)), enc(AP_YANCHOR, float(v))]
        if prop == "align":
            return [enc(AP_XPOS, float(v[0])), enc(AP_XANCHOR, float(v[0])),
                    enc(AP_YPOS, float(v[1])), enc(AP_YANCHOR, float(v[1]))]
        if prop in ("rotate", "subpixel", "transform_anchor"):
            return []
        raise Unknown("atl prop " + prop)

    def atl_track(self, statements, out, tracks):
        for st in statements:
            n = type(st).__name__
            if n == "RawBlock":
                self.atl_track(st.statements, out, tracks)
            elif n == "RawMultipurpose":
                props = []
                for e in st.expressions or []:
                    name = str(e[0] if isinstance(e, tuple) else e).strip()
                    pos = POSITIONS.get(name) or self.transforms.get(name)
                    if pos:
                        for pid, val in zip((AP_XPOS, AP_XANCHOR, AP_YPOS, AP_YANCHOR), pos):
                            if val != KEEP:
                                props.append((pid, 0, val * 10))
                    else:
                        warn("atl-expr", name)
                for k, v in st.properties:
                    try:
                        props += self.atl_props(k, ast.literal_eval(str(v).strip()))
                    except (Unknown, ValueError, SyntaxError) as e:
                        warn("atl-prop", f"{k}={v}: {e}")
                w = str(st.warper)
                dur = 0.0
                if st.duration is not None:
                    try:
                        dur = float(str(st.duration))
                    except ValueError:
                        warn("atl-duration", str(st.duration))
                wid = ATL_WARP.get(w)
                if wid is None:
                    warn("atl-warper", w)
                    wid = 1
                if wid == 0 and dur > 0:
                    wid = 5 if not props else 1
                out += [0, wid, int(dur * 1000), len(props)]
                for pr in props:
                    out += list(pr)
            elif n == "RawRepeat":
                out += [1, -1 if st.repeats is None else int(str(st.repeats))]
            elif n == "RawParallel":
                for b in st.blocks:
                    t = []
                    self.atl_track(b.statements, t, tracks)
                    if t:
                        tracks.append(t)
            else:
                warn("atl-stmt", n)

    def atl_program(self, statements):
        tracks, main = [], []
        self.atl_track(statements, main, tracks)
        if main:
            tracks.insert(0, main)
        if not tracks:
            return -1
        prog = [len(tracks)]
        for t in tracks:
            prog += [len(t)] + t
        key = tuple(prog)
        if key not in self.atl_index:
            self.atl_index[key] = len(self.atl_progs)
            self.atl_progs.append(prog)
        return self.atl_index[key]

    def image_from_atl_children(self, atl):
        """'contains' blocks (blink/unblink): timed groups of child images with own motion."""
        entries, t = [], 0.0
        for st in atl.statements:
            n = type(st).__name__
            if n == "RawChild":
                for e in entries:
                    if e[3] < 0:
                        e[3] = int(t * 1000)
                for child in st.children:
                    sub, rest = None, []
                    for cs in child.statements:
                        if sub is None and type(cs).__name__ == "RawMultipurpose" and cs.expressions \
                                and not cs.properties:
                            expr = cs.expressions[0]
                            val = ev(ast.parse(str(expr[0] if isinstance(expr, tuple) else expr).strip(),
                                               mode="eval").body, self.env)
                            sub = self.image_from_value(val)
                        else:
                            rest.append(cs)
                    if sub is None:
                        raise Unknown("contains without image")
                    entries.append([sub, self.atl_program(rest), int(t * 1000), -1])
            elif n == "RawMultipurpose" and str(st.warper) == "pause":
                t += float(str(st.duration))
            else:
                raise Unknown("atl children " + n)
        return {"kind": IMG_ATL, "entries": entries}

    def image_from_atl(self, atl):
        """Simple frame animations: 'img' / pause t / 'img' / ... [repeat]."""
        if any(type(st).__name__ == "RawChild" for st in atl.statements):
            return self.image_from_atl_children(atl)
        frames = []
        repeat = 0
        for st in atl.statements:
            n = type(st).__name__
            if n == "RawRepeat":
                repeat = 1
                continue
            if n != "RawMultipurpose":
                raise Unknown("atl " + n)
            for e in st.expressions:
                expr = e[0] if isinstance(e, tuple) else e
                val = ev(ast.parse(str(expr).strip(), mode="eval").body, self.env)
                frames.append([self.image_from_value(val), 0.0])
            if str(st.duration) not in ("0", "None") and frames:
                frames[-1][1] += float(str(st.duration))
        if not frames:
            raise Unknown("atl empty")
        if len(frames) == 1:
            return frames[0][0]
        return {"kind": IMG_ANIM, "frames": [tuple(f) for f in frames], "repeat": repeat}

    def finalize_images(self):
        """Resolve name references and flatten anim frames into image indices."""
        def resolve(rec, depth=0):
            if rec.get("kind") == "ref":
                if depth > 8 or rec["ref"] not in self.image_index:
                    warn("image-ref-missing", " ".join(rec["ref"]))
                    return {"kind": IMG_NONE}
                return resolve(self.images[self.image_index[rec["ref"]]], depth + 1)
            return rec

        for i, rec in enumerate(self.images):
            name = rec.get("name")
            rec = resolve(rec)
            if rec.get("kind") == IMG_ANIM:
                fr = []
                for sub, dur in rec["frames"]:
                    sub = resolve(sub)
                    if sub.get("kind") == IMG_ANIM:
                        sub = resolve(sub["frames"][0][0])
                    sub = dict(sub)
                    sub["name"] = ""
                    self.images.append(sub)
                    fr.append((len(self.images) - 1, dur))
                rec = dict(rec, frames=fr)
            elif rec.get("kind") == IMG_ATL:
                ents = []
                for sub, prog, t0, t1 in rec["entries"]:
                    sub = dict(resolve(sub))
                    sub["name"] = ""
                    self.images.append(sub)
                    ents.append((len(self.images) - 1, prog, t0, t1))
                rec = dict(rec, entries=ents)
            rec = dict(rec)
            rec["name"] = name
            self.images[i] = rec

    # ---------- expressions
    def var(self, name):
        if name.startswith("store."):
            name = name[6:]
        if name not in self.vars:
            self.vars[name] = len(self.vars)
        return self.vars[name]

    def expr(self, src):
        """Compile a Python expression to an RPN program; returns expr id."""
        src = str(src).strip()
        try:
            tree = ast.parse(src, mode="eval").body
        except SyntaxError:
            warn("expr-syntax", src)
            tree = ast.Constant(False)
        out = []
        self._ex(tree, out)
        out.append(EX["END"])
        self.exprs.append(out)
        return len(self.exprs) - 1

    def _ex(self, n, out):
        if isinstance(n, ast.Constant):
            v = n.value
            if v is None:
                v = 0
            if isinstance(v, str):
                v = strhash(v)
            out += [EX["INT"], int(v)]
        elif isinstance(n, (ast.Name, ast.Attribute)):
            name = dotted(n)
            if name in ("True", "False", "None"):
                out += [EX["INT"], 1 if name == "True" else 0]
            elif name == "persistent.hentai":
                out += [EX["INT"], 0]
            elif name == "_preferences.language":
                out += [EX["INT"], 0]  # russian == None
            else:
                out += [EX["VAR"], self.var(name)]
        elif persistent_name(n):
            out += [EX["VAR"], self.var(persistent_name(n))]
        elif isinstance(n, ast.Compare) and len(n.ops) == 1 and isinstance(n.ops[0], ast.In) \
                and "persistent.endings.values()" in ast.unparse(n.comparators[0]):
            # True in {i for i in persistent.endings.values()} -> any ending seen
            for i, e in enumerate(ENDINGS):
                out += [EX["VAR"], self.var("persistent.endings." + e)]
                if i:
                    out.append(EX["OR"])
        elif isinstance(n, ast.UnaryOp):
            self._ex(n.operand, out)
            out.append(EX["NOT"] if isinstance(n.op, ast.Not) else EX["NEG"])
        elif isinstance(n, ast.BoolOp):
            self._ex(n.values[0], out)
            for v in n.values[1:]:
                self._ex(v, out)
                out.append(EX["AND"] if isinstance(n.op, ast.And) else EX["OR"])
        elif isinstance(n, ast.Compare):
            # a < b < c -> (a<b) and (b<c)
            left = n.left
            first = True
            for op, right in zip(n.ops, n.comparators):
                if isinstance(right, ast.Constant) and isinstance(right.value, str) or \
                        isinstance(left, ast.Constant) and isinstance(left.value, str):
                    txt = ast.unparse(n)
                    if "_preferences.language" in txt:
                        # language checks: russian -> None
                        out += [EX["INT"], 1 if isinstance(op, ast.NotEq) else 0]
                    else:
                        # string variables hold strhash ids
                        self._ex(left, out)
                        self._ex(right, out)
                        out.append(EX["NE"] if isinstance(op, (ast.NotEq, ast.IsNot)) else EX["EQ"])
                else:
                    self._ex(left, out)
                    self._ex(right, out)
                    out.append({ast.Eq: EX["EQ"], ast.NotEq: EX["NE"], ast.Lt: EX["LT"],
                                ast.LtE: EX["LE"], ast.Gt: EX["GT"], ast.GtE: EX["GE"],
                                ast.Is: EX["EQ"], ast.IsNot: EX["NE"]}.get(type(op), EX["EQ"]))
                if not first:
                    out.append(EX["AND"])
                first = False
                left = right
        elif isinstance(n, ast.BinOp):
            self._ex(n.left, out)
            self._ex(n.right, out)
            out.append({ast.Add: EX["ADD"], ast.Sub: EX["SUB"], ast.Mult: EX["MUL"],
                        ast.Div: EX["DIV"], ast.FloorDiv: EX["DIV"], ast.Mod: EX["MOD"]}
                       .get(type(n.op), EX["ADD"]))
        else:
            warn("expr-unsupported", ast.unparse(n))
            out += [EX["INT"], 0]

    # ---------- code emission
    def emit(self, code, op, *args):
        code.append(OP[op])
        code.extend(args)

    def label_ref(self, code, name):
        self.fixups.append((code, len(code), name))
        code.append(0)

    def compile_block(self, stmts, code):
        for s in stmts or []:
            self.compile_stmt(s, code)

    def compile_stmt(self, s, code):
        n = type(s).__name__
        if n == "Label":
            self.labels[s.name] = len(code)
            self.compile_block(s.block, code)
        elif n == "Translate":
            if s.language is None:
                self.compile_block(s.block, code)
        elif n in ("EndTranslate", "TranslateString", "Pass", "Image", "Transform",
                   "Define", "Style", "Screen"):
            pass
        elif n == "Init":
            self.compile_init(s.block)
        elif n == "Say":
            self.compile_say(s, code)
        elif n == "Scene":
            self.emit(code, "SCENE")
            if s.imspec and s.imspec[0]:
                self.compile_show(s.imspec, code, getattr(s, "atl", None))
        elif n == "Show":
            self.compile_show(s.imspec, code, s.atl)
        elif n == "Hide":
            name, expr, tag = s.imspec[:3]
            self.emit(code, "HIDE", self.S(tag or name[0]))
        elif n == "With":
            self.emit(code, "WITH", self.transition(s.expr))
        elif n == "UserStatement":
            self.compile_user(s, code)
        elif n == "Python":
            self.compile_python(str(s.code), code)
        elif n == "If":
            end_fix = []
            for cond, block in s.entries:
                c = str(cond).strip()
                if c == "persistent.hentai":
                    c = "False"
                if c == "False":
                    continue
                if c == "True":
                    self.compile_block(block, code)
                    break
                self.emit(code, "JZ", self.expr(c))
                jz_pos = len(code)
                code.append(0)
                self.compile_block(block, code)
                self.emit(code, "JUMP")
                end_fix.append(len(code))
                code.append(0)
                code[jz_pos] = len(code)
            for p in end_fix:
                code[p] = len(code)
        elif n == "Menu":
            self.compile_menu(s, code)
        elif n == "Jump" and s.target == "cards_gameloop" and not s.expression:
            self.compile_cards(code)
        elif n == "Jump":
            if s.expression:
                warn("jump-expression", s.target)
                self.emit(code, "UNSUPPORTED", self.S("jump expression " + str(s.target)))
            else:
                self.emit(code, "JUMP")
                self.label_ref(code, s.target)
        elif n == "Call":
            self.emit(code, "CALL")
            self.label_ref(code, s.label)
        elif n == "Return":
            self.emit(code, "RET")
        else:
            warn("stmt-unsupported", n)

    def compile_init(self, block):
        for s in block or []:
            n = type(s).__name__
            if n == "Python":
                tree = parse_py(s.code)
                if tree is None:
                    continue
                for st in tree.body:
                    if isinstance(st, ast.Assign) and len(st.targets) == 1 \
                            and isinstance(st.targets[0], (ast.Name, ast.Attribute)):
                        try:
                            v = ev(st.value, {})
                        except Unknown:
                            continue
                        if isinstance(v, (bool, int)):
                            self.var_init[self.var(dotted(st.targets[0]))] = int(v)

    def add_text_image(self, name):
        """show <ptext image> <variable or literal>: bake the (russian) text at compile time."""
        style, size = self.ptext[name[0]]
        arg = " ".join(name[1:])
        text = self.str_vars.get(arg)
        if text is None:
            v = self.env.get(arg)
            text = v if isinstance(v, str) else arg
        st = lambda k, d: self.env.get(f"style.{style}.{k}", d)
        shadow = st("drop_shadow", None)
        rec = {"kind": IMG_TEXT, "text": text, "size": size,
               "color": parse_color(st("color", "#fff")),
               "shadow": parse_color(st("drop_shadow_color", "#000")) if shadow else 0}
        self.add_image(name, rec)

    def compile_say(self, s, code):
        what = s.what
        if s.who == "th":
            what = self.env.get("th_prefix", "~ ") + what + self.env.get("th_suffix", " ~")
        who = s.who
        if code is self.code:
            self.say_pcs.append(len(code))
        self.emit(code, "SAY", self.character(who), self.S(what))
        if s.with_:
            self.emit(code, "WITH", self.transition(s.with_))

    def compile_show(self, imspec, code, atl=None):
        name, expr, tag, at_list, layer, zorder, behind = imspec[:7]
        atl_id = self.atl_program(atl.statements) if atl is not None else -1
        if code is self.code:
            self.debug_pcs.setdefault(" ".join(name), []).append(len(code))
        if expr:
            warn("show-expression", str(expr))
            return
        tag = tag or name[0]
        pos = (KEEP, KEEP, KEEP, KEEP)
        if at_list:
            at = str(at_list[0]).strip()
            if at in POSITIONS:
                pos = POSITIONS[at]
            elif at in self.transforms:
                pos = self.transforms[at]
            else:
                warn("at-unknown", at)
        beh = self.S(behind[0]) if behind else -1
        z = int(str(zorder)) if zorder and str(zorder).lstrip("-").isdigit() else 0
        name = tuple(name)
        if name[0] in self.ptext and len(name) >= 2 and name not in self.image_index:
            self.add_text_image(name)
        if name in self.image_index:
            self.emit(code, "SHOW", self.S(tag), self.image_index[name], *pos, beh, z, atl_id)
        else:
            # attribute-based lookup at runtime (Ren'Py image attributes)
            warn("show-attr", " ".join(name))
            self.emit(code, "SHOW_ATTR", self.S(tag), self.S(" ".join(name)), *pos, beh, z, atl_id)

    def compile_user(self, s, code):
        line = s.line.strip()
        parsed = s.parsed
        head = parsed[0] if isinstance(parsed, tuple) else None
        d = {}
        if isinstance(parsed, tuple) and len(parsed) > 1 and isinstance(parsed[1], rpyc.Node):
            d = {k: (str(v) if v is not None else None) for k, v in (vars(parsed[1]).get("_map") or {}).items()}
        word = line.split()[0].split("(")[0]
        if head == ("window", "show") or line == "window show":
            self.emit(code, "WINDOW", 1)
        elif head == ("window", "hide") or line == "window hide":
            self.emit(code, "WINDOW", 0)
        elif line.startswith("nvl clear"):
            self.emit(code, "NVL_CLEAR")
        elif word == "pause":
            delay = d.get("delay")
            ms = -1
            if delay and delay != "None":
                try:
                    ms = int(float(ast.literal_eval(delay)) * 1000)
                except (ValueError, SyntaxError):
                    pass
            self.emit(code, "PAUSE", ms, 0)
        elif word in ("play", "queue"):
            chan = d.get("channel")
            chan = ast.literal_eval(chan.lstrip("u")) if chan and chan != "None" else head[1]
            fexpr = d.get("file", "")
            try:
                f = ev(ast.parse(fexpr, mode="eval").body, self.env)
                if isinstance(f, list):
                    f = f[0]
                f = self.asset(f)
            except (Unknown, SyntaxError) as e:
                warn("play-file-unknown", f"{fexpr}: {e}")
                return
            fadein = int(float(d.get("fadein") or 0) * 1000)
            loop = d.get("loop")
            lp = (1 if loop == "True" else 0) if loop not in (None, "None") else (1 if chan in LOOP_CHANNELS else 0)
            self.emit(code, "PLAY", self.S(chan), self.S(f), fadein, lp)
        elif word == "stop":
            chan = d.get("channel")
            chan = ast.literal_eval(chan.lstrip("u")) if chan and chan != "None" else head[1]
            fo = d.get("fadeout")
            fo = int(float(fo) * 1000) if fo and fo != "None" else 0
            self.emit(code, "STOP", self.S(chan), fo)
        else:
            warn("user-unsupported", line)

    # python one-liners from the scenario
    PY_PATTERNS = [
        (r"persistent\.sprite_time\s*=\s*['\"](\w+)['\"]$", "spritetime"),
        (r"(day|sunset|night|prolog)_time\(\)$", "timeofday"),
        (r"renpy\.pause\s*\(\s*([\d.]+)?\s*(?:,\s*hard\s*=\s*(True|False))?\s*\)$", "pause"),
        (r"new_chapter\(\s*(-?\d+)\s*,\s*translation_new\[\"(\w+)\"\]\s*\)$", "chapter"),
        (r"set_mode_(adv|nvl)\(\)$", "mode"),
        (r"renpy\.notify\(\s*translation_new\[\"(\w+)\"\]\s*\)$", "notify"),
        (r"volume\(\s*([\d.]+)\s*,\s*['\"](\w+)['\"]\s*\)$", "volume"),
        (r"nvl_clear\(\)$", "nvlclear"),
        (r"show_map\(\)$", "map_show"),
        (r"disable_all_zones\(\)$", "map_disable_all"),
        (r"enable_all_zones\(\)$", "map_enable_all"),
        (r"set_zone\(\s*['\"](\w+)['\"]\s*,\s*['\"](\w+)['\"]\s*\)$", "map_set_zone"),
        (r"reset_zone\(\s*['\"](\w+)['\"]\s*\)$", "map_reset_zone"),
        (r"enable_empty_zone\(\s*['\"](\w+)['\"]\s*\)$", "map_enable_empty"),
        (r"reset_current_zone\(\)$", "map_reset_current"),
        (r"disable_current_zone\(\)$", "map_disable_current"),
        (r"set_chibi\(\s*['\"](\w+)['\"]\s*,\s*['\"](\w*)['\"]\s*\)$", "map_set_chibi"),
        (r"reset_chibi\(\s*['\"](\w+)['\"]\s*\)$", "map_reset_chibi"),
        (r"init_map_zones\(\)$", "map_enable_all"),
        (r"renpy\.show\(\s*['\"]credits credits_text['\"]\s*,\s*\[(\w+)\]", "credits"),
        (r"volume\(\s*d3_volume\s*,\s*['\"](\w+)['\"]\s*\)$", "volume_restore"),
        (r"ui\.jumpsoutofcontext\(\s*['\"](\w+)['\"]\s*\)$", "jump"),
        (r"renpy\.movie_cutscene\(\s*['\"]([\w/]+)\.ogv['\"]", "movie"),
        (r"mine_eval\(\s*['\"](left|right)['\"]\s*\)$", "mine"),
    ]
    PY_IGNORE = re.compile(r"^(renpy\.block_rollback|reload_names|backdrop\s*=|persistent\.replay|"
                           r"renpy\.save_persistent|save_name|_window_subtitle|skip_text_blocks|"
                           r"renpy\.music\.set_volume|show_achievement|achievement\.|config\.|_skipping|renpy\.transition\(\s*None|show_cards\(\))")

    def compile_python(self, src, code):
        src = src.strip()
        lines = [l for l in src.splitlines() if l.strip() and not l.strip().startswith("#")]
        if len(lines) != 1:
            # multi-line: try plain assignments, else unsupported
            tree = parse_py(src)
            if tree and all(isinstance(st, (ast.Assign, ast.AugAssign)) for st in tree.body):
                for st in tree.body:
                    self.compile_assign(st, code, src)
                return
            if "generate_cards" in src and tree:
                self.compile_cards_setup(tree, code, src)
                return
            mv = re.search(r"^\s*volume\(\s*([\d.]+)\s*,\s*['\"](\w+)['\"]\s*\)\s*$", src, re.M)
            if mv and "d3_volume" in src:
                # remember-and-lower music volume (day 3); restored by volume(d3_volume, ...)
                self.emit(code, "VOLUME", self.S(mv.group(2)), int(float(mv.group(1)) * 1000))
                return
            warn("python-block", src[:80])
            self.emit(code, "UNSUPPORTED", self.S(src[:200]))
            return
        line = lines[0].strip()
        if self.PY_IGNORE.match(line):
            return
        for pat, kind in self.PY_PATTERNS:
            m = re.match(pat, line)
            if not m:
                continue
            if kind == "spritetime":
                self.emit(code, "SPRITETIME", TIMES[m.group(1)])
            elif kind == "timeofday":
                self.emit(code, "TIMEOFDAY", TIMES[m.group(1)])
            elif kind == "pause":
                ms = int(float(m.group(1)) * 1000) if m.group(1) else -1
                self.emit(code, "PAUSE", ms, 1 if m.group(2) == "True" else 0)
            elif kind == "chapter":
                title = self.env["translation_new"].get(m.group(2), m.group(2))
                self.emit(code, "CHAPTER", int(m.group(1)), self.S(title))
            elif kind == "mode":
                self.emit(code, "MODE", 1 if m.group(1) == "nvl" else 0)
            elif kind == "notify":
                self.emit(code, "NOTIFY", self.S(self.env["translation_new"].get(m.group(1), m.group(1))))
            elif kind == "volume":
                self.emit(code, "VOLUME", self.S(m.group(2)), int(float(m.group(1)) * 1000))
            elif kind == "nvlclear":
                self.emit(code, "NVL_CLEAR")
            elif kind == "map_show":
                self.emit(code, "MAP_SHOW")
            elif kind == "map_disable_all":
                self.emit(code, "MAP_DISABLE_ALL")
            elif kind == "map_enable_all":
                self.emit(code, "MAP_ENABLE_ALL")
            elif kind == "map_set_zone":
                self.emit(code, "MAP_SET_ZONE", self.zone(m.group(1)))
                self.label_ref(code, m.group(2))
            elif kind == "map_reset_zone":
                self.emit(code, "MAP_RESET_ZONE", self.zone(m.group(1)))
            elif kind == "map_enable_empty":
                self.emit(code, "MAP_ENABLE_EMPTY", self.zone(m.group(1)))
            elif kind == "map_reset_current":
                self.emit(code, "MAP_RESET_CURRENT")
            elif kind == "map_disable_current":
                self.emit(code, "MAP_DISABLE_CURRENT")
            elif kind == "map_set_chibi":
                self.emit(code, "MAP_SET_CHIBI", self.zone(m.group(1)), self.chibi(m.group(2)))
            elif kind == "credits":
                y0, dur, y1 = self.credits_transform(m.group(1))
                text = self.env["translation_new"].get("credits", "")
                self.emit(code, "CREDITS", self.S(text), int(dur * 1000), int(y0 * 1000), int(y1 * 1000))
            elif kind == "volume_restore":
                self.emit(code, "VOLUME", self.S(m.group(1)), 1000)
            elif kind == "jump":
                self.emit(code, "JUMP")
                self.label_ref(code, m.group(1))
            elif kind == "movie":
                self.debug_pcs.setdefault("@movie", []).append(len(code))
                self.emit(code, "MOVIE", self.S(m.group(1)))
            elif kind == "mine":
                self.compile_mine(0 if m.group(1) == "left" else 1, code)
            elif kind == "map_reset_chibi":
                self.emit(code, "MAP_SET_CHIBI", self.zone(m.group(1)), -1)
            return
        tree = parse_py(line)
        if tree and len(tree.body) == 1 and isinstance(tree.body[0], (ast.Assign, ast.AugAssign)):
            self.compile_assign(tree.body[0], code, line)
            return
        warn("python-call", line.split("(")[0])
        self.emit(code, "UNSUPPORTED", self.S(line[:200]))

    def credits_transform(self, name):
        """ending_transform: xalign .5, ypos A, linear D ypos B -> (A, D, B)."""
        if not hasattr(self, "_atl_cache"):
            self._atl_cache = {}
            for f in self.scenario_files:
                for s in rpyc.walk(rpyc.load(f)):
                    if type(s).__name__ == "Transform":
                        nums = []

                        def walk(o):
                            if type(o).__name__ == "PyExpr":
                                try:
                                    nums.append(float(str(o)))
                                except ValueError:
                                    pass
                            elif isinstance(o, rpyc.Node):
                                for v in vars(o).values():
                                    walk(v)
                            elif isinstance(o, (list, tuple)):
                                for v in o:
                                    walk(v)
                        walk(s.atl)
                        self._atl_cache[s.varname] = nums
        nums = self._atl_cache.get(name, [])
        if len(nums) != 4:
            warn("credits-transform", f"{name}: {nums}")
            return 1.3, 87.0, -1.55
        return nums[1], nums[2], nums[3]

    # day 4 mine labyrinth: native version of the scenario's python mine_eval()
    MINE_ROUTES = ("fail", "sl", "dv", "us", "un")

    def compile_mine(self, d, code):
        mine_map = self.env.get("mine_map")
        if not isinstance(mine_map, dict):
            warn("mine-map-missing")
            self.emit(code, "UNSUPPORTED", self.S("mine_eval"))
            return
        point, prev = self.var("point"), self.var("previous_point")
        route, back = self.var("mine_route"), self.var("back_to_start")
        q = lambda v: repr(str(v))

        def cond_jz(src):  # emits JZ, returns fixup position
            self.emit(code, "JZ", self.expr(src))
            code.append(0)
            return len(code) - 1

        def set_(var, src):
            self.emit(code, "SET", var, self.expr(src))

        def jump(label):
            self.emit(code, "JUMP")
            self.label_ref(code, label)

        # 1. move: point, previous_point = mine_map[point][previous_point][d], point
        done = []
        for p, nexts in mine_map.items():
            for pr, opts in nexts.items():
                fx = cond_jz(f"point == {q(p)} and previous_point == {q(pr)}")
                set_(prev, q(p))
                set_(point, q(opts[d]))
                self.emit(code, "JUMP")
                done.append(len(code))
                code.append(0)
                code[fx] = len(code)
        for fx in done:
            code[fx] = len(code)

        def by_route(suffix):
            for r in self.MINE_ROUTES:
                fx = cond_jz(f"mine_route == {q(r)}")
                jump(f"{r}_{suffix}")
                code[fx] = len(code)

        def fail_or_girls(suffix):
            fx = cond_jz("mine_route == 'fail'")
            jump(f"fail_{suffix}")
            code[fx] = len(code)
            jump(f"girls_{suffix}")

        # 2. outcomes
        fx = cond_jz("point == 'exit'")
        by_route("mine_exit")
        code[fx] = len(code)
        fx = cond_jz("point == 'coalface'")
        set_(point, q("13"))
        set_(prev, q("coalface"))
        by_route("mine_coalface")
        code[fx] = len(code)
        for came, to in (("10", "3"), ("3", "10")):
            fx = cond_jz(f"point == 'halt' and previous_point == {q(came)}")
            set_(point, q(to))
            set_(prev, q("halt"))
            fail_or_girls("mine_halt")
            code[fx] = len(code)
        fx = cond_jz("back_to_start and point == '1'")
        fail_or_girls("mine_return_to_start")
        code[fx] = len(code)
        set_(back, "True")
        jump("mine_crossroad")

    def compile_assign(self, st, code, src):
        if isinstance(st, ast.AugAssign):
            tgt = st.target
            value = ast.BinOp(left=tgt, op=st.op, right=st.value)
        else:
            if len(st.targets) != 1:
                warn("assign-multi", src)
                return
            tgt, value = st.targets[0], st.value
        if persistent_name(tgt):
            name = persistent_name(tgt)
        elif isinstance(tgt, (ast.Name, ast.Attribute)):
            name = dotted(tgt)
        else:
            warn("assign-target", src[:60])
            return
        if isinstance(value, (ast.Dict, ast.List)):
            warn("assign-nonint", src[:60])
            return
        if isinstance(value, ast.Constant) and isinstance(value.value, str):
            old = self.str_vars.get(name)
            if old is None or not re.search("[а-яА-Я]", old):
                self.str_vars[name] = value.value
        self.emit(code, "SET", self.var(name), self.expr(ast.unparse(value)))

    def compile_menu(self, s, code):
        items = [(label, cond, block) for label, cond, block in s.items]
        caption = [it for it in items if it[2] is None]
        choices = [it for it in items if it[2] is not None]
        for label, _, _ in caption:
            self.emit(code, "SAY", self.character(None), self.S(label))
        self.emit(code, "MENU", len(choices))
        slots = []
        for label, cond, block in choices:
            c = str(cond).strip()
            code.append(self.S(label))
            code.append(-1 if c == "True" else self.expr(c))
            slots.append(len(code))
            code.append(0)
        end_fix = []
        for (label, cond, block), slot in zip(choices, slots):
            code[slot] = len(code)
            self.compile_block(block, code)
            self.emit(code, "JUMP")
            end_fix.append(len(code))
            code.append(0)
        for p in end_fix:
            code[p] = len(code)

    # ---------- camp map
    def zone(self, name):
        for i, z in enumerate(self.map_zones):
            if z[0] == name:
                return i
        warn("map-zone-unknown", name)
        return 0

    def chibi(self, key):
        for i, c in enumerate(self.map_chibi):
            if c[0] == key:
                return i
        return -1

    def collect_map(self):
        zones = self.env.get("map_zones") or {}
        self.map_zones = []
        # map_zones values contain bg_tmp_image(u"name") calls -> parse source instead
        src = ""
        for s in rpyc.walk(rpyc.load(os.path.join(self.game, "media.rpyc"))):
            if type(s).__name__ == "Python" and "map_zones" in str(s.code) and "position" in str(s.code):
                src = str(s.code)
        for m in re.finditer(r'"(\w+)"\s*:\s*\{"position":\[(\d+),(\d+),(\d+),(\d+)\],"default_bg":bg_tmp_image\(u"([^"]+)"\)', src):
            self.map_zones.append((m.group(1), m.group(6), *map(int, m.group(2, 3, 4, 5))))
        self.map_chibi = []
        for m in re.finditer(r'"(\?|\w+)"\s*:\s*get_image\("(maps/map_icon_n\d+\.png)"\)', src):
            self.map_chibi.append((m.group(1), self.asset("images/" + m.group(2))))
        self.map_pics = [self.asset("images/maps/" + f) for f in ("map.jpg", "map_available.jpg", "map_selected.jpg")]
        self.asset("images/gui/title_menu/mainmenu_ground.jpg")
        if not self.map_zones:
            warn("map-zones-missing", "")

    # ---------- card game (stub: outcome menu)
    def card_assets(self):
        """Register the card textures / sounds the engine looks up by path."""
        if getattr(self, "_card_assets_done", False):
            return
        self._card_assets_done = True
        pics = [f"images/cards/{v}_{t}.png" for v in range(1, 14) for t in CARD_SUITS]
        pics += ["images/cards/cover.png", "images/misc/none.png", "images/misc/up.png",
                 "images/misc/down.png"]
        for p in pics:
            self.S(t3x_path(self.asset(p)))
        sfx = [f"deal_card_{i}" for i in range(1, 5)] + [f"take_card_{i}" for i in range(1, 4)] + \
              ["choose_card_1", "choose_card_2"]
        for f in sfx:
            self.asset(f"sound/sfx/cardgame/new/{f}.ogg")
        self.S("bg hall")

    def compile_cards_setup(self, tree, code, src):
        """python: dialogs = {...}; VISIBLE = ..; generate_cards(bg, dialogs); rival = CardGameRivalX(set, name)"""
        self.card_assets()
        dialogs, rival_kind, name, who = {}, 0, "", "un"
        for st in tree.body:
            if isinstance(st, ast.Assign) and isinstance(st.targets[0], ast.Name):
                tgt = st.targets[0].id
                if tgt == "dialogs":
                    dialogs = ast.literal_eval(st.value)
                elif tgt in ("VISIBLE", "INVISIBLE"):
                    self.compile_assign(st, code, src)
                elif tgt == "rival" and isinstance(st.value, ast.Call):
                    rival_kind = CARD_RIVALS.get(ast.unparse(st.value.func), 0)
                    args = st.value.args
                    who = ast.unparse(args[0]).replace("_avatar_set", "")
                    try:
                        name = ev(args[1], self.env)
                    except Unknown:
                        name = who
        body = self.S(t3x_path(self.asset(f"images/avatars/{who}/{who}-body.png")))
        emo = self.S(t3x_path(self.asset(f"images/avatars/{who}/{who}-{AVATAR_EMO0.get(who, 'emo01')}.png")))
        self.emit(code, "CARDS_SETUP", rival_kind, self.S(name), body, emo, len(dialogs))
        for (cycles, state, kind), label in dialogs.items():
            if state not in CARD_STATES:
                warn("cards-state", state)
            code += [cycles, CARD_STATES.index(state) if state in CARD_STATES else -1, 1 if kind == "jump" else 0]
            self.label_ref(code, label)

    def compile_cards(self, code):
        self.emit(code, "CARDS")

    # ---------- driver
    def collect_transforms(self):
        self.transforms = {}
        for f in self.globals_files:
            for s in rpyc.walk(rpyc.load(f)):
                if type(s).__name__ != "Transform":
                    continue
                props = {}
                for st in s.atl.statements:
                    if type(st).__name__ == "RawMultipurpose":
                        for k, v in st.properties:
                            try:
                                props[k] = ast.literal_eval(str(v))
                            except (ValueError, SyntaxError):
                                pass
                xa, ya = props.get("xalign"), props.get("yalign")
                xpos = props.get("xpos", xa if xa is not None else 0.5)
                xanc = props.get("xanchor", xa if xa is not None else 0.5)
                ypos = props.get("ypos", ya if ya is not None else 0.0)
                yanc = props.get("yanchor", ya if ya is not None else 0.0)
                if isinstance(xpos, (int, float)) and isinstance(ypos, (int, float)):
                    self.transforms[s.varname] = tuple(int(round(float(v) * 1000)) if isinstance(v, float) or v in (0, 1) else KEEP
                                                       for v in (xpos, xanc, ypos, yanc))

    def run(self):
        self.load_all()
        self.collect_env()
        self.collect_transforms()
        self.collect_map()
        self.collect_images()
        self.character(None)
        self.character("th")
        for f in self.scenario_files:
            self.compile_block(rpyc.load(f), self.code)
        self.emit(self.code, "END")
        for code, pos, name in self.fixups:
            if name not in self.labels:
                warn("label-missing", name)
                code[pos] = len(self.code) - 1  # END
            else:
                code[pos] = self.labels[name]
        self.finalize_images()

    # ---------- output
    def write(self, out_dir):
        os.makedirs(out_dir, exist_ok=True)
        S = self.S
        # pre-intern everything
        for name, kind, *_ in self.transitions:
            S(name)
        img_recs = []
        for rec in self.images:
            img_recs.append(rec)
            S(rec.get("name") or "")
            for p, *_ in rec.get("layers", []):
                S(t3x_path(p))
            if rec.get("kind") == IMG_TEXT:
                S(rec["text"])
        for who, name, cols, kind in self.chars:
            S(who), S(name or "")
        for v in self.vars:
            S(v)
        for l in self.labels:
            S(l)
        for p in self.map_pics:
            S(t3x_path(p))
        for key, name, *_ in self.map_zones:
            S(key), S(name)
        for key, p in self.map_chibi:
            S(key), S(t3x_path(p))
        S(t3x_path("images/gui/title_menu/mainmenu_ground.jpg"))

        b = bytearray()
        w = lambda *xs: b.extend(struct.pack("<" + "i" * len(xs), *xs))  # noqa: E731

        b += b"ESB1"
        # strings
        blob = bytearray()
        offs = []
        for s in S.list:
            offs.append(len(blob))
            blob += s.encode("utf-8") + b"\0"
        w(len(offs), len(blob))
        w(*offs) if offs else None
        b += blob
        while len(b) % 4:
            b += b"\0"
        # vars
        w(len(self.vars))
        for name, i in sorted(self.vars.items(), key=lambda x: x[1]):
            w(S(name), self.var_init.get(i, 0))
        # labels
        w(len(self.labels))
        for name, pc in self.labels.items():
            w(S(name), pc)
        # characters
        w(len(self.chars))
        for who, name, cols, kind in self.chars:
            w(S(who), S(name) if name else -1, kind, *[c & 0xFFFFFFFF if c < 0x80000000 else c - (1 << 32) for c in cols])
        # transitions
        w(len(self.transitions))
        for name, kind, t1, t2, t3, color in self.transitions:
            w(S(name), kind, int(t1 * 1000), int(t2 * 1000), int(t3 * 1000), to_i32(color))
        # images
        w(len(img_recs))
        for rec in img_recs:
            k = rec.get("kind", IMG_NONE)
            if k == "ref":
                k = IMG_NONE
            w(S(rec.get("name") or ""), k)
            if k == IMG_FILES:
                w(rec.get("w", 0), rec.get("h", 0), len(rec["layers"]), rec.get("gray", 0))
                w(*[to_i32(t) for t in rec["tint"]])
                for p, x, y in rec["layers"]:
                    w(S(t3x_path(p)), x, y)
            elif k in (IMG_SOLID, IMG_SNOW):
                w(to_i32(rec["color"]))
            elif k == IMG_TEXT:
                w(S(rec["text"]), rec["size"], to_i32(rec["color"]), to_i32(rec["shadow"]))
            elif k == IMG_ATL:
                w(len(rec["entries"]))
                for idx, prog, t0, t1 in rec["entries"]:
                    w(idx, prog, t0, t1)
            elif k == IMG_ANIM:
                w(len(rec["frames"]), rec.get("repeat", 0))
                for idx, dur in rec["frames"]:
                    w(idx, int(dur * 1000))
        # expressions
        w(len(self.exprs))
        for e in self.exprs:
            w(len(e), *e)
        # code
        w(len(self.code))
        w(*self.code)
        # camp map
        w(*[S(t3x_path(p)) for p in self.map_pics])
        w(len(self.map_zones))
        for key, name, x1, y1, x2, y2 in self.map_zones:
            w(S(key), S(name), x1, y1, x2, y2)
        w(len(self.map_chibi))
        for key, p in self.map_chibi:
            w(S(key), S(t3x_path(p)))
        w(S(t3x_path("images/gui/title_menu/mainmenu_ground.jpg")))
        # ATL programs
        w(len(self.atl_progs))
        for prog in self.atl_progs:
            w(len(prog), *prog)
        # SAY positions (save anchors)
        w(len(self.say_pcs), *self.say_pcs)
        # labels to start from
        with open(os.path.join(out_dir, "script.bin"), "wb") as f:
            f.write(b)
        assets = sorted(self.assets | {p for rec in img_recs for p, *_ in rec.get("layers", [])})
        with open(os.path.join(os.path.dirname(os.path.abspath(out_dir)), "debug_show_pcs.json"), "w") as f:
            json.dump(self.debug_pcs, f, ensure_ascii=False)
        # files the game references but this copy does not contain (map chibi icons,
        # images from compiled-out branches): the engine simply skips them
        index = rpa.read_index(os.path.join(self.game, "archive.rpa"))
        absent = [p for p in assets if p not in index and not os.path.exists(os.path.join(self.game, p))]
        if absent:
            print(f"{len(absent)} referenced files are not in this copy of the game (skipped)")
            if os.environ.get("ES_VERBOSE"): print("\n".join("  " + p for p in absent))
        assets = [p for p in assets if p not in absent]
        with open(os.path.join(out_dir, "assets.json"), "w") as f:
            json.dump(assets, f, indent=0, ensure_ascii=False)
        self.write_gallery(out_dir, set(assets))
        return len(b), len(assets)

    def write_gallery(self, out_dir, present):
        """gallery.txt: "<cg|bg> <image name>\t<source file>" for every illustration / background
        the story shows (story order, one entry per picture, only files this copy has)."""
        seen_paths, rows = set(), []
        for name, pcs in sorted(self.debug_pcs.items(), key=lambda kv: min(kv[1])):
            kind = name.split(" ")[0]
            key = tuple(name.split(" "))
            if kind not in ("cg", "bg") or key not in self.image_index:
                continue
            layers = self.images[self.image_index[key]].get("layers", [])
            if len(layers) != 1 or layers[0][0] not in present or layers[0][0] in seen_paths:
                continue
            path = layers[0][0]
            if not path.startswith(("images/cg/", "images/bg/")):
                continue
            seen_paths.add(path)
            rows.append(f"{kind} {name}\t{path}")
        # music room of the original (screens.rpy: music_box = {"Title": "sound/music/x.ogg", ...})
        for st in rpyc.walk(rpyc.load(os.path.join(self.game, "screens.rpyc"))):
            if type(st).__name__ == "Python" and "music_box" in str(st.code):
                for title, path in re.findall(r'"([^"]+)"\s*:\s*"(sound/music/[^"]+)"', str(st.code)):
                    if path in present:
                        rows.append(f"mu {title}\t{path}")
                break
        text = "\n".join(rows) + "\n"
        path = os.path.join(out_dir, "gallery.txt")
        old = open(path, encoding="utf-8").read() if os.path.exists(path) else None
        if text != old:  # unchanged list: keep the mtime, thumbnails stay up to date
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
        print(f"gallery: {sum(r.startswith('cg') for r in rows)} illustrations, "
              f"{sum(r.startswith('bg') for r in rows)} backgrounds, {sum(r.startswith('mu') for r in rows)} tracks")


def to_i32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v >= 0x80000000 else v


def t3x_path(p):
    return os.path.splitext(p)[0] + ".t3x"


def parse_color(c):
    """'#rgb' / '#rrggbb' / '#rrggbbaa' -> 0xRRGGBBAA"""
    if isinstance(c, (list, tuple)):
        r, g, bb = c[:3]
        a = c[3] if len(c) > 3 else 255
        return (r << 24) | (g << 16) | (bb << 8) | a
    c = str(c).lstrip("#")
    if len(c) in (3, 4):
        c = "".join(ch * 2 for ch in c)
    if len(c) == 6:
        c += "ff"
    return int(c, 16)


def pack_tint(r, g, b):
    cl = lambda x: max(0, min(255, int(round(float(x) * 255))))  # noqa: E731
    return (cl(r) << 16) | (cl(g) << 8) | cl(b)


def main(argv=None):
    game, out = (sys.argv[1:] if argv is None else argv)[:2]
    c = Compiler(game)
    c.run()
    size, nassets = c.write(out)
    print(f"script.bin: {size} bytes, {len(c.code)} code words, {len(c.labels)} labels, "
          f"{len(c.vars)} vars, {len(c.exprs)} exprs, {len(c.images)} images, "
          f"{len(c.chars)} chars, {len(c.transitions)} transitions, {nassets} assets")
    print("\nwarnings:")
    for k, v in warn.c.most_common():
        print(f"  {v:6} {k:22} e.g. {warn.examples[k][:90]}")


if __name__ == "__main__":
    main()
