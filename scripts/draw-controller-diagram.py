"""Fill the Quest controller template with TMFOXR's controller bindings.

Usage:
    python scripts/draw-controller-diagram.py TEMPLATE.png [OUTPUT.png]

The template is a 2160x1055 picture of both Touch controllers with leader
lines running to three grey boxes per side. The bindings below follow
src/virtual_joypad.cpp (races and game menus) and the settings overlay in
src/d3d9_proxy.cpp (VR settings).

Each entry is (heading, [(mode, text), ...]). A mode of None is a plain line:
a control that does one thing outside VR settings needs no tag. VR settings
lines are greyed out, since most players never need them.
"""

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# Coordinates are in template pixels (2160 x 1055).
TEMPLATE_SIZE = (2160, 1055)

RACE = "Race"
MENUS = "Menus"
VR = "VR settings"
UNUSED = "unused"  # greyed out, no tag

MODE_COLORS = {
    RACE: (196, 64, 32),
    MENUS: (30, 110, 60),
}

HEADING_COLOR = (12, 32, 110)
TEXT_COLOR = (30, 34, 44)
VR_COLOR = (128, 136, 150)

# Left panel: text right-aligned against the leader lines; y is the line.
LEFT_PANEL = [
    (110, [("Left trigger", [(None, "Brake"), (VR, "Previous tab")])]),
    (275, [("Y", [(None, "Change camera (cycles 1, 2, 3)")])]),
    (407, [("Left stick", [(None, "Steer / navigate")])]),
    (632, [("X", [(None, "Open / close VR settings")])]),
]

# Single-row entries, (y, heading, (mode, text)): the detail sits beside the
# heading because the line leaves no room below it.
LEFT_INLINE = [
    (497, "\u2261  Menu", (None, "Pause")),
]

# Right panel: text left-aligned after the leader lines.
RIGHT_PANEL = [
    (110, [("Right trigger", [(None, "Accelerate"), (VR, "Next tab")])]),
    (276, [("B", [(RACE, "Restart"), (MENUS, "Back")])]),
    (429, [("Right stick", [(UNUSED, "Not used")])]),
    (632, [("A", [(RACE, "Respawn at checkpoint"), (MENUS, "Select")])]),
]

# Bottom boxes (left, top, right, bottom) for the grips, text centred.
LEFT_GRIP_BOX = (673, 924, 1043, 1033)
RIGHT_GRIP_BOX = (1088, 924, 1459, 1033)
LEFT_GRIP = ("Left grip", [(VR, "Slow slider adjust")])
RIGHT_GRIP = ("Right grip", [(VR, "Fast slider adjust")])

LEFT_TEXT_RIGHT_EDGE = 630
RIGHT_TEXT_LEFT_EDGE = 1545

HEADING_SIZE = 34
LINE_SIZE = 26
HEADING_STEP = 40
LINE_STEP = 32
GROUP_GAP = 8


def load_font(names, size):
    for name in names:
        for folder in (Path("C:/Windows/Fonts"), Path("/usr/share/fonts/truetype/dejavu")):
            path = folder / name
            if path.exists():
                return ImageFont.truetype(str(path), size)
    return ImageFont.load_default(size)


HEADING_FONT = load_font(["segoeuib.ttf", "arialbd.ttf", "DejaVuSans-Bold.ttf"], HEADING_SIZE)
MODE_FONT = load_font(["segoeuib.ttf", "arialbd.ttf", "DejaVuSans-Bold.ttf"], LINE_SIZE)
LINE_FONT = load_font(["segoeui.ttf", "arial.ttf", "DejaVuSans.ttf"], LINE_SIZE)


def line_segments(mode, text):
    """A detail line as [(text, font, colour), ...]."""
    if mode is None:
        return [(text, LINE_FONT, TEXT_COLOR)]
    if mode == UNUSED:
        return [(text, LINE_FONT, VR_COLOR)]
    if mode == VR:
        return [(mode + ":  ", MODE_FONT, VR_COLOR), (text, LINE_FONT, VR_COLOR)]
    return [(mode + ":  ", MODE_FONT, MODE_COLORS[mode]), (text, LINE_FONT, TEXT_COLOR)]


def segments_width(draw, segments):
    return sum(draw.textlength(text, font=font) for text, font, _ in segments)


def draw_segments(draw, segments, x, y, align):
    """Draws a line with its vertical middle at y."""
    width = segments_width(draw, segments)
    if align == "right":
        x -= width
    elif align == "center":
        x -= width / 2
    for text, font, colour in segments:
        draw.text((x, y), text, font=font, fill=colour, anchor="lm")
        x += draw.textlength(text, font=font)


def block_rows(groups):
    """Flattens heading groups into rows of (segments, step)."""
    rows = []
    for index, (heading, lines) in enumerate(groups):
        if index:
            rows.append((None, GROUP_GAP))
        rows.append(([(heading, HEADING_FONT, HEADING_COLOR)], HEADING_STEP))
        rows.extend((line_segments(mode, text), LINE_STEP) for mode, text in lines)
    return rows


def draw_block(draw, groups, x, first_y, align):
    """The first heading sits on first_y (the leader line); the rest follows below."""
    y = first_y
    previous_step = None
    for segments, step in block_rows(groups):
        if previous_step is not None:
            y += (previous_step + step) / 2
        previous_step = step
        if segments:
            draw_segments(draw, segments, x, y, align)


def draw_centered_block(draw, groups, box):
    rows = [row for row in block_rows(groups) if row[0]]
    height = sum(step for _, step in rows)
    left, top, right, bottom = box
    y = (top + bottom) / 2 - height / 2
    for segments, step in rows:
        draw_segments(draw, segments, (left + right) / 2, y + step / 2, "center")
        y += step


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    template = Path(sys.argv[1])
    output = Path(sys.argv[2]) if len(sys.argv) > 2 else template.with_name("quest-controls-tmfoxr.png")

    image = Image.open(template).convert("RGB")
    scale = (image.width / TEMPLATE_SIZE[0], image.height / TEMPLATE_SIZE[1])
    if abs(scale[0] - 1) > 0.01 or abs(scale[1] - 1) > 0.01:
        # Draw at template size so the coordinates above line up.
        image = image.resize(TEMPLATE_SIZE, Image.LANCZOS)
    draw = ImageDraw.Draw(image)

    for y, groups in LEFT_PANEL:
        draw_block(draw, groups, LEFT_TEXT_RIGHT_EDGE, y, "right")
    for y, heading, (mode, text) in LEFT_INLINE:
        segments = line_segments(mode, text) + [("    ", LINE_FONT, TEXT_COLOR),
                                                (heading, HEADING_FONT, HEADING_COLOR)]
        draw_segments(draw, segments, LEFT_TEXT_RIGHT_EDGE, y, "right")
    for y, groups in RIGHT_PANEL:
        draw_block(draw, groups, RIGHT_TEXT_LEFT_EDGE, y, "left")
    draw_centered_block(draw, [LEFT_GRIP], LEFT_GRIP_BOX)
    draw_centered_block(draw, [RIGHT_GRIP], RIGHT_GRIP_BOX)

    image.save(output)
    print(output)


if __name__ == "__main__":
    main()
