#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Regenerate graphics_options.h, the Graphics page's option list.

    gen_options.py [options.json] [-o graphics_options.h] [--check]

The list is the graphics drivers' own: graphics_options.json here is a copy
of build-agent-profiles/options.json from the Mesa work. Given a path, the
script first copies that file over graphics_options.json, so the tree keeps
building on its own:

    ./gen_options.py <Mesa build>/options.json

RULE (the owner's): whenever a driver switch is created or changed, it goes
into the drivers' options.json and this script is run again in the same piece
of work, and the Graphics help topics in main.c are brought up to date. To
make a stale list noticed, the script stops with an error (exit code 1) when
an option has no label or no help, when an override names an option or a
choice that is no longer in the list, and on anything else it cannot use.
--check writes nothing and fails if graphics_options.h is not what would be
generated (build.sh runs it).

The drivers' format: an array of objects with
    name     the variable, also the registry value's name
    label    shown on the row (at most 47 characters; under 40 fits best)
    help     shown under the list when the row is selected
    type     "bool" (values 1 and 0), "choice" or "number"
    choices  [{"value", "label"}]; value "" means "leave the variable unset"
    min, max for a number
    default  the driver's default, as value text
    default_32bit  (bool only) another default in 32-bit programs
    drivers  any of "vulkan", "opengl", "d3d"
    risk     "safe" or "experimental": which section the row is in
    needs    which driver build has the option

How the page shows them:
  - A choice with exactly the two values true/false or 1/0 (the driconf
    options, which only take the words) is an on/off switch that writes
    those two texts.
  - A bool with default_32bit different from default has no single default,
    so it becomes the choice Automatic (unset) / On / Off.
  - Everything else as it is.

graphics_options.display.json (1.0.5) lists the Mali display driver's
(maliwddm) own settings in the same format, with drivers ["display"] only.
They are not variables: each is a REG_DWORD in the driver's Device Parameters
key, read when the adapter starts (after a restart), for every program, so
the page shows them for All games only, in a section of their own. Their
values (bool, choice values, default) must be decimal numbers. Source: the
unified driver tree's docs/SETTINGS.md and drivers/maliwddm (MwSetting).
The same rule applies: a new display driver setting goes into that file.

graphics_options.overrides.json holds what the panel words differently from
the drivers' list, by option name, so a newer list never loses it:
    {"NAME": {"label": "...", "help": "...", "step": 16,
              "choices": {"<value>": "<label>"}}}
Every key is optional. "step" is the -/+ step of a number.
"""
import argparse
import json
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SNAPSHOT = os.path.join(HERE, "graphics_options.json")
OVERRIDES = os.path.join(HERE, "graphics_options.overrides.json")
DISPLAY = os.path.join(HERE, "graphics_options.display.json")
DRIVERS = {"vulkan": "GFX_VULKAN", "opengl": "GFX_OPENGL", "d3d": "GFX_D3D", "display": "GFX_DISPLAY"}
DWORD_RE = re.compile(r"^[0-9]{1,10}$")
LABEL_MAX = 47          # Item.label[48] in main.c
CHOICE_MAX = 39         # Item.choice[][40]
VALUE_MAX = 63          # GFX_VALUE_MAX - 1
HELP_MAX = 500
NEEDS_MAX = 160
NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]{0,63}$")
OVERRIDE_KEYS = {"label", "help", "step", "choices"}
AUTOMATIC = "Automatic (default)"


def fail(message):
    sys.exit("gen_options.py: ERROR: " + message)


def cstr(text):
    """A wide C string literal; anything outside ASCII as \\x escapes."""
    out = []
    hexed = False
    for ch in text:
        code = ord(ch)
        if ch in '"\\':
            out.append("\\" + ch)
            hexed = False
        elif ch == "\n":
            out.append("\\n")
            hexed = False
        elif 32 <= code < 127:
            # A hex escape swallows following hex digits: split the literal.
            if hexed and ch in "0123456789abcdefABCDEF":
                out.append('" L"')
            out.append(ch)
            hexed = False
        elif code <= 0xFFFF:
            out.append("\\x%04x" % code)
            hexed = True
        else:
            fail("character outside the Basic Multilingual Plane in %r" % text)
    return 'L"' + "".join(out) + '"'


def as_text(value):
    if value is None:
        return ""
    if isinstance(value, bool):
        return "1" if value else "0"
    return str(value)


def as_bool(value, where):
    text = as_text(value).lower()
    if text in ("1", "true"):
        return True
    if text in ("0", "false"):
        return False
    fail("%s: default %r is not 1 or 0" % (where, value))


def load(path, what):
    try:
        with open(path, encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, ValueError) as error:
        fail("%s %s: %s" % (what, path, error))


def generate(options, overrides, source):
    if not isinstance(options, list) or not options:
        fail("%s: expected a non-empty array of options" % source)
    if not isinstance(overrides, dict):
        fail("the overrides file must be an object keyed by option name")

    names = [option.get("name", "") for option in options if isinstance(option, dict)]
    for name, override in overrides.items():
        if name not in names:
            fail("override for %s, which is not in %s any more: remove or rename the override" % (name, source))
        if not isinstance(override, dict) or set(override) - OVERRIDE_KEYS:
            fail("override for %s: only %s are understood" % (name, ", ".join(sorted(OVERRIDE_KEYS))))

    choice_tables = []
    rows = []
    seen = set()
    counts = {"safe": 0, "experimental": 0}
    for index, option in enumerate(options):
        if not isinstance(option, dict):
            fail("%s: entry %d is not an object" % (source, index))
        name = option.get("name", "")
        where = name or "option %d" % index
        if not NAME_RE.match(name):
            fail("%s: the name must be a variable name of at most 64 characters" % where)
        if name.lower() in seen:
            fail("%s: listed twice" % where)
        seen.add(name.lower())
        override = overrides.get(name, {})

        # The owner's rule: no option reaches the page without its words.
        if not (option.get("label") or "").strip():
            fail("%s has no label in %s: every driver option needs a label and a help text" % (where, source))
        if not (option.get("help") or "").strip():
            fail("%s has no help in %s: every driver option needs a label and a help text" % (where, source))
        label = (override.get("label") or option["label"]).strip()
        help_text = (override.get("help") or option["help"]).strip()
        needs = (option.get("needs") or "").strip()
        if len(label) > LABEL_MAX:
            fail("%s: label longer than %d characters: %r (shorten it, or add one to the overrides)"
                 % (where, LABEL_MAX, label))
        if len(help_text) > HELP_MAX or len(needs) > NEEDS_MAX:
            fail("%s: help over %d or needs over %d characters" % (where, HELP_MAX, NEEDS_MAX))

        kind = option.get("type")
        drivers = option.get("drivers") or []
        if not drivers:
            fail("%s: no drivers listed" % where)
        for driver in drivers:
            if driver not in DRIVERS:
                fail("%s: unknown driver %r" % (where, driver))
        display = "display" in drivers
        if display and len(drivers) != 1:
            fail("%s: a display driver setting names no other driver" % where)
        mask = " | ".join(DRIVERS[d] for d in ("vulkan", "opengl", "d3d", "display") if d in drivers)
        risk = option.get("risk")
        if risk not in counts:
            fail("%s: risk must be safe or experimental" % where)
        counts[risk] += 1

        choices = [(as_text(c.get("value")), (c.get("label") or "").strip()) for c in option.get("choices") or []]
        choice_labels = override.get("choices") or {}
        on_text, off_text = "1", "0"
        if kind == "bool":
            if choice_labels:
                fail("override for %s: it is a switch and has no choices to name" % where)
            default = "1" if as_bool(option.get("default"), where) else "0"
            if "default_32bit" in option and as_bool(option["default_32bit"], where) != (default == "1"):
                # No single default: Automatic leaves the variable unset.
                kind, default = "choice", ""
                choices = [("", AUTOMATIC), ("1", "On"), ("0", "Off")]
        elif kind == "choice":
            if len(choices) < 2 or len(choices) > 24:
                fail("%s: a choice needs 2 to 24 choices" % where)
            values = [value for value, _ in choices]
            if len(set(values)) != len(values):
                fail("%s: a choice value is listed twice" % where)
            for value in choice_labels:
                if value not in values:
                    fail("override for %s: choice %r is not in %s any more" % (where, value, source))
            default = as_text(option.get("default"))
            if default not in values:
                fail("%s: default %r is not one of the choices" % (where, default))
            if "default_32bit" in option:
                fail("%s: default_32bit is only understood on a bool" % where)
            if sorted(values) in (["false", "true"], ["0", "1"]):
                # The two words of a driconf option, or 1/0: a switch.
                if choice_labels:
                    fail("override for %s: it is shown as a switch and has no choices to name" % where)
                kind = "bool"
                on_text, off_text = ("true", "false") if "true" in values else ("1", "0")
            else:
                choices = [(value, choice_labels.get(value) or text) for value, text in choices]
        elif kind != "number":
            fail("%s: type must be bool, choice or number" % where)

        table, count, low, high, step = "NULL", 0, 0, 0, 1
        on, off = "NULL", "NULL"
        if kind != "number" and "step" in override:
            fail("override for %s: step is for a number" % where)
        if kind == "bool":
            ctype = "GFX_BOOL"
            on, off = cstr(on_text), cstr(off_text)
        elif kind == "choice":
            ctype = "GFX_CHOICE"
            lines = []
            for value, text in choices:
                if not text:
                    fail("%s: choice %r has no label" % (where, value))
                if len(text) > CHOICE_MAX:
                    fail("%s: choice label longer than %d characters: %r" % (where, CHOICE_MAX, text))
                if len(value) > VALUE_MAX:
                    fail("%s: choice value too long: %r" % (where, value))
                lines.append("    {%s, %s}," % (cstr(value), cstr(text)))
            table = "GfxChoices%d" % index
            count = len(choices)
            choice_tables.append("static const GfxChoice %s[] = {\n%s\n};" % (table, "\n".join(lines)))
        else:
            ctype = "GFX_NUMBER"
            if choice_labels:
                fail("override for %s: it is a number and has no choices to name" % where)
            try:
                low, high = int(option["min"]), int(option["max"])
                step = int(override.get("step", option.get("step", 1)))
            except (KeyError, TypeError, ValueError):
                fail("%s: a number needs whole-number min and max" % where)
            if high <= low or step <= 0:
                fail("%s: max must be above min and step positive" % where)
            default = as_text(option.get("default"))
            if default:
                try:
                    if not low <= int(default) <= high:
                        fail("%s: default %s is outside %d..%d" % (where, default, low, high))
                except ValueError:
                    fail("%s: default %r is not a whole number" % (where, default))

        if display:
            # A REG_DWORD: every value the page can write is a number.
            texts = [default] + ([on_text, off_text] if kind == "bool" else [v for v, _ in choices])
            if kind == "number" or any(not DWORD_RE.match(t) or int(t) > 0xFFFFFFFF for t in texts):
                fail("%s: a display driver setting is a bool or choice of decimal DWORD values" % where)
        rows.append(
            "    {%s, %s,\n     %s,\n     %s, %s, %d, %d, %d, %d, %s, %s, %s, %s, %s, %s},"
            % (cstr(name), cstr(label), cstr(help_text), ctype, table, count, low, high, step,
               cstr(default), on, off, mask, "TRUE" if risk == "experimental" else "FALSE",
               cstr(needs) if needs else "NULL"))

    text = """// SPDX-License-Identifier: GPL-2.0-only
//
// The options of the Graphics page. GENERATED by gen_options.py from
// graphics_options.json (the drivers' options.json),
// graphics_options.display.json (the display driver's settings) and
// graphics_options.overrides.json: change those and run gen_options.py
// again; do not edit this file by hand.
#pragma once

typedef enum { GFX_BOOL, GFX_CHOICE, GFX_NUMBER } GfxType;

#define GFX_VULKAN 1u
#define GFX_OPENGL 2u
#define GFX_D3D 4u
#define GFX_DISPLAY 8u         // maliwddm: a REG_DWORD in Device Parameters, all programs, after a restart

typedef struct {
    const wchar_t *value;      // "" = leave the variable unset
    const wchar_t *label;
} GfxChoice;

typedef struct {
    const wchar_t *name;       // the variable, and the registry value's name
    const wchar_t *label;
    const wchar_t *help;
    GfxType type;
    const GfxChoice *choices;
    int choiceCount;
    int min, max, step;        // GFX_NUMBER
    const wchar_t *def;        // the driver's default as value text; "" = unset
    const wchar_t *on, *off;   // GFX_BOOL: the texts written
    unsigned drivers;          // GFX_VULKAN | GFX_OPENGL | GFX_D3D, or GFX_DISPLAY alone
    BOOL experimental;
    const wchar_t *needs;      // which driver build has it, or NULL
} GfxOption;

%s

static const GfxOption GfxOptions[] = {
%s
};
""" % ("\n\n".join(choice_tables), "\n".join(rows))
    return text, counts


def check_help(options, overrides):
    """Every option's label must be named in the help topics (HelpTopics) of main.c."""
    try:
        with open(os.path.join(HERE, "main.c"), encoding="utf-8") as handle:
            source = handle.read()
    except OSError as error:
        fail("cannot read main.c to check the help topics: %s" % error)
    start = source.find("HelpTopics[] = {")
    end = source.find("\n};", start)
    if start < 0 or end < 0:
        fail("main.c has no HelpTopics array")
    topic = source[start:end]
    topic = re.sub(r'"\s*L"', "", topic)          # adjacent string literals are one text
    missing = []
    for option in options:
        label = (overrides.get(option["name"], {}).get("label") or option["label"]).strip()
        label = re.sub(r"\s*\(.*\)$", "", label)   # "Geometry heap size (MB)": the name is enough
        if label not in topic:
            missing.append("%s (\"%s\")" % (option["name"], label))
    if missing:
        fail('not named in the help topics in main.c: %s. Add each to the "Graphics options" topic '
             "of its group (HelpTopics in main.c)." % ", ".join(missing))


def main():
    parser = argparse.ArgumentParser(description="Regenerate graphics_options.h from the drivers' option list.")
    parser.add_argument("json", nargs="?", help="the drivers' options.json; copied over graphics_options.json first")
    parser.add_argument("-o", "--output", default=os.path.join(HERE, "graphics_options.h"))
    parser.add_argument("--check", action="store_true", help="write nothing; fail if the header is out of date")
    args = parser.parse_args()

    if args.json and os.path.abspath(args.json) != SNAPSHOT:
        load(args.json, "cannot read")          # refuse to copy a broken file
        if args.check:
            fail("--check takes no list: it checks the copy in graphics_options.json")
        shutil.copyfile(args.json, SNAPSHOT)
    options = load(SNAPSHOT, "cannot read")
    source = os.path.basename(SNAPSHOT)
    if os.path.exists(DISPLAY):
        display = load(DISPLAY, "cannot read")
        if not isinstance(display, list) or not isinstance(options, list):
            fail("%s: expected an array of options" % os.path.basename(DISPLAY))
        for option in display:
            if not isinstance(option, dict) or option.get("drivers") != ["display"]:
                fail("%s: every entry needs \"drivers\": [\"display\"]" % os.path.basename(DISPLAY))
        options = options + display
        source += " + " + os.path.basename(DISPLAY)
    overrides = load(OVERRIDES, "cannot read") if os.path.exists(OVERRIDES) else {}
    text, counts = generate(options, overrides, source)
    check_help(options, overrides)

    if args.check:
        try:
            with open(args.output, encoding="utf-8") as handle:
                current = handle.read()
        except OSError:
            current = None
        if current != text:
            fail("%s is out of date: run gen_options.py" % os.path.basename(args.output))
        print("gen_options.py: %s is up to date (%d options)" % (os.path.basename(args.output), len(options)))
        return
    with open(args.output, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    print("gen_options.py: %s: %d options (%d safe, %d experimental), %d overrides"
          % (os.path.basename(args.output), len(options), counts["safe"], counts["experimental"], len(overrides)))


if __name__ == "__main__":
    main()
