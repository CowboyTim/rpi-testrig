#!/usr/bin/env python3
"""Generates rig.svg in this folder: the two-chip test rig (PC -> ESP32-C3 bridge -> SPI ->
ESP32-S3 device -> Raspberry Pi Zero W), with the MOSFET switch for the Pi's power.

Block-level: nets are named (the net labels match the firmware), not an EDA netlist. Power and
ground use net labels where a wire would have to cross another net.

Run:  python3 docs/schematic/make_schematic.py"""
import os

W, H = 1720, 1000
out = []
def add(s): out.append(s)

def text(x, y, s, size=13, anchor="start", bold=False, color="#222"):
    weight = ' font-weight="bold"' if bold else ""
    s = s.replace("&", "&amp;").replace("<", "&lt;")
    add(f'<text x="{x}" y="{y}" font-size="{size}" text-anchor="{anchor}" fill="{color}"{weight}>{s}</text>')

def box(x, y, w, h, title, lines=()):
    add(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="6" fill="#ffffff" stroke="#333" stroke-width="2"/>')
    text(x + 12, y + 22, title, size=15, bold=True)
    for i, l in enumerate(lines):
        text(x + 12, y + 42 + i * 17, l, size=12, color="#444")

def wire(pts, color="#1565c0", dash=None, width=2):
    p = " ".join(f"{x},{y}" for x, y in pts)
    d = f' stroke-dasharray="{dash}"' if dash else ""
    add(f'<polyline points="{p}" fill="none" stroke="{color}" stroke-width="{width}"{d}/>')

def dot(x, y, color="#222"):
    add(f'<circle cx="{x}" cy="{y}" r="4" fill="{color}"/>')

def resistor(x, y, label, vertical=True, color="#333"):
    if vertical:
        add(f'<rect x="{x-7}" y="{y-20}" width="14" height="40" fill="#fff" stroke="{color}" stroke-width="2"/>')
        text(x + 11, y + 4, label, size=11, color=color)
    else:
        add(f'<rect x="{x-20}" y="{y-7}" width="40" height="14" fill="#fff" stroke="{color}" stroke-width="2"/>')
        text(x, y - 11, label, size=11, anchor="middle", color=color)

def gnd_symbol(x, y):
    """GND symbol with its stub on top at (x, y)."""
    wire([(x, y), (x, y + 8)], color="#000")
    for i, w in enumerate((12, 8, 4)):
        wire([(x - w, y + 8 + i * 4), (x + w, y + 8 + i * 4)], color="#000")

def net(x, y, name, color="#c62828", anchor="start"):
    """A net label: the name is the connection, no wire needed."""
    text(x, y, name, size=12, bold=True, color=color, anchor=anchor)

add(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" font-family="Helvetica, Arial, sans-serif">')
add(f'<rect width="{W}" height="{H}" fill="#fafafa"/>')
text(30, 36, "Test rig: PC -> ESP32-C3 bridge -> SPI -> ESP32-S3 device -> Raspberry Pi Zero W", size=20, bold=True)
text(30, 58, "Block-level schematic. Net names match the firmware (bridge/bridge.ino, usbdev/usbdev.ino). Not an EDA netlist.", size=12, color="#555")

# ---- PC ----
box(40, 90, 230, 84, "PC", ["Python or Perl script", "CDC serial /dev/ttyACM*"])
wire([(270, 132), (400, 132)], color="#333")
text(276, 126, "USB-C (CDC)", size=11, color="#333")

# ---- bridge: ESP32-C3 ----
C3X, C3Y, C3W, C3H = 400, 90, 330, 300
box(C3X, C3Y, C3W, C3H, "ESP32-C3 bridge (bridge1)", ["CDC over USB-C to the PC", "SPI master to the S3"])

# ---- device: ESP32-S3 ----
S3X, S3Y, S3W, S3H = 1010, 90, 300, 300
box(S3X, S3Y, S3W, S3H, "ESP32-S3 device (usbdev1)", ["SPI slave from the C3"])

# SPI: bridge pins (right edge) <-> device pins (left edge), straight across
spi = [("SCK", "GPIO3", "GPIO12 SCLK", 160),
       ("MOSI", "GPIO6", "GPIO11 MOSI", 190),
       ("MISO", "GPIO5", "GPIO13 MISO", 220),
       ("CS", "GPIO0", "GPIO10 CS", 250)]
for name, c3pin, s3pin, y in spi:
    wire([(C3X + C3W, y), (S3X, y)], color="#1565c0")
    text(C3X + C3W - 10, y - 5, f"{c3pin} {name} (out)" if name != "MISO" else f"{c3pin} MISO (in)",
         size=11, anchor="end")
    text(S3X + 10, y - 5, s3pin, size=11)
text((C3X + C3W + S3X) / 2, 146, "SPI, 32-byte frames", size=11, anchor="middle", color="#555")
# READY from the S3 back to the C3
wire([(S3X, 280), (C3X + C3W, 280)], color="#6a1b9a")
text(C3X + C3W - 10, 275, "GPIO7 READY (in)", size=11, anchor="end", color="#6a1b9a")
text(S3X + 10, 275, "GPIO9 READY (out)", size=11, color="#6a1b9a")
# POWER_GATE from the C3 to the Pi's power switch, goes down later
text(C3X + C3W - 10, 326, "GPIO4 POWER_GATE (out)", size=11, anchor="end", color="#c62828")

# ---- Pi ----
PIX, PIY, PIW, PIH = 1420, 90, 260, 280
box(PIX, PIY, PIW, PIH, "Raspberry Pi Zero W (target)")
# I2C: S3 master (GPIO8 SDA, GPIO14 SCL) -> Pi BSC slave pins 18/19, 100 ohm in series.
# Drawn low, in the empty part of both boxes.
wire([(S3X + S3W, 300), (PIX, 300)], color="#2e7d32")
wire([(S3X + S3W, 320), (PIX, 320)], color="#2e7d32")
resistor(1380, 300, "100", vertical=False, color="#2e7d32")
resistor(1380, 320, "100", vertical=False, color="#2e7d32")
text(S3X + S3W - 10, 296, "GPIO8 SDA", size=11, color="#2e7d32", anchor="end")
text(S3X + S3W - 10, 316, "GPIO14 SCL", size=11, color="#2e7d32", anchor="end")
text(PIX + 12, 296, "GPIO18 SDA (BSC slave)", size=11, color="#2e7d32")
text(PIX + 12, 316, "GPIO19 SCL (BSC slave)", size=11, color="#2e7d32")
# pull-ups (4.7k to +3V3) on the S3 side of the series resistors
wire([(1320, 300), (1320, 272)], color="#2e7d32")
resistor(1320, 286, "4.7k", vertical=True, color="#2e7d32")
net(1320, 264, "+3V3", color="#2e7d32", anchor="middle")
wire([(1340, 320), (1340, 348)], color="#2e7d32")
resistor(1340, 334, "4.7k", vertical=True, color="#2e7d32")
net(1340, 362, "+3V3", color="#2e7d32", anchor="middle")
# USB-C data cable S3 <-> Pi OTG (no VBUS)
wire([(S3X + S3W, 240), (PIX, 240)], color="#6a1b9a", dash="6 4")
text(S3X + S3W + 6, 233, "USB-C data", size=11, color="#6a1b9a")
text(PIX + 12, 255, "OTG port (USB data)", size=11, color="#6a1b9a")
text(PIX + 12, 270, "VBUS not connected", size=10, color="#6a1b9a")
# 5V in and GND on the Pi: net labels, inside the box so they do not meet the I2C lines
wire([(PIX - 4, 200), (PIX, 200)], color="#c62828", width=3)
net(PIX + 12, 214, "+5V_PI")
text(PIX + 80, 214, "5V IN (pin 2/4)", size=11)
text(PIX + 12, 186, "GND (pin 6)", size=11)
gnd_symbol(PIX + 200, 180)
net(PIX + 216, 186, "GND", color="#000")

# ---- supplies ----
box(40, 420, 230, 84, "Supply A (always on)", ["5V for the C3 and S3", "own supply, not the Pi's"])
net(276, 468, "+5V_A")
wire([(270, 462), (280, 462)], color="#c62828", width=3)
box(40, 560, 230, 84, "Supply B (switched)", ["5V for the Pi only", "cut by Q1"])
net(276, 608, "+5V_B")
wire([(270, 602), (280, 602)], color="#c62828", width=3)

# 5V_A to the C3 and the S3: net labels at the boards
wire([(520, C3Y + C3H), (520, 440)], color="#c62828", width=3)
net(526, 440, "+5V_A")
wire([(1160, S3Y + S3H), (1160, 440)], color="#c62828", width=3)
net(1166, 440, "+5V_A")

# ---- Q1: P-FET high-side switch between supply B and the Pi 5V ----
Q1X, Q1Y = 740, 520
add(f'<rect x="{Q1X}" y="{Q1Y}" width="110" height="56" rx="4" fill="#fff8e1" stroke="#333" stroke-width="2"/>')
text(Q1X + 55, Q1Y + 22, "Q1  P-FET", size=13, bold=True, anchor="middle")
text(Q1X + 55, Q1Y + 40, "AO3401A", size=11, anchor="middle", color="#444")
# pins: S left, D right, G bottom
wire([(Q1X - 20, Q1Y + 28), (Q1X, Q1Y + 28)], color="#c62828", width=3)
net(Q1X - 24, Q1Y + 24, "+5V_B", anchor="end")
text(Q1X - 6, Q1Y + 44, "S", size=10, anchor="end")
wire([(Q1X + 110, Q1Y + 28), (Q1X + 140, Q1Y + 28)], color="#c62828", width=3)
net(Q1X + 146, Q1Y + 24, "+5V_PI")
text(Q1X + 104, Q1Y + 44, "D", size=10, anchor="end")
wire([(Q1X + 55, Q1Y + 56), (Q1X + 55, 660)], color="#333")      # gate node G1 = Q2 drain
text(Q1X + 60, Q1Y + 72, "G", size=10)

# R1: pull-up, gate to source (Q1 off by default)
wire([(Q1X + 55, 620), (Q1X - 40, 620), (Q1X - 40, Q1Y + 28), (Q1X - 20, Q1Y + 28)], color="#333")
resistor(Q1X - 10, 620, "R1 10k", vertical=False)
dot(Q1X + 55, 620)

# ---- Q2: N-FET, level shifter from the C3 GPIO4 ----
Q2X, Q2Y = 740, 660
add(f'<rect x="{Q2X}" y="{Q2Y}" width="110" height="56" rx="4" fill="#e8f5e9" stroke="#333" stroke-width="2"/>')
text(Q2X + 55, Q2Y + 22, "Q2  N-FET", size=13, bold=True, anchor="middle")
text(Q2X + 55, Q2Y + 40, "2N7002 (60 V)", size=11, anchor="middle", color="#444")
# pins: G left, D top, S bottom
wire([(Q2X + 55, Q2Y), (Q2X + 55, 660 - 0)], color="#333") if False else None
wire([(Q2X + 55, Q2Y + 56), (Q2X + 55, 790)], color="#000")     # source to GND bus
text(Q2X + 60, Q2Y + 72, "S", size=10)
wire([(Q2X - 20, Q2Y + 28), (Q2X, Q2Y + 28)], color="#c62828")  # gate from R2
text(Q2X - 6, Q2Y + 32, "G", size=10, anchor="end")
text(Q2X + 60, Q2Y - 6, "D", size=10)

# R2: C3 GPIO4 -> 100 ohm -> Q2 gate
wire([(C3X + C3W, 332), (640, 332), (640, Q2Y + 28), (Q2X - 20, Q2Y + 28)], color="#c62828")
resistor(640, 480, "R2 100", vertical=True, color="#c62828")
# R3: Q2 gate pull-down to GND (Pi off at power-up)
wire([(Q2X - 20, Q2Y + 28), (720, Q2Y + 28), (720, 760)], color="#333")
resistor(720, 782, "R3 10k", vertical=True)
wire([(720, 802), (720, 830)], color="#000")

# Q1 gate node to the Q2 drain (Q2 top edge at Q2X+55) via the vertical at x=795
wire([(Q1X + 55, 660), (Q2X + 55, 660)], color="#333")
dot(Q1X + 55, 660)

# ---- GND bus ----
GNDY = 830
wire([(60, GNDY), (1680, GNDY)], color="#000", width=3)
text(60, GNDY + 20, "GND (common to all boards and both supplies)", size=11, color="#000")
wire([(420, C3Y + C3H), (420, GNDY)], color="#000")  # C3 GND
wire([(1040, S3Y + S3H), (1040, GNDY)], color="#000")  # S3 GND
wire([(Q2X + 55, Q2Y + 56), (Q2X + 55, GNDY)], color="#000")

# supplies' GND: net labels at the supply boxes
net(262, 500, "GND", color="#000", anchor="end")
net(262, 640, "GND", color="#000", anchor="end")

# ---- notes ----
notes = [
    "Notes",
    "1. Supply A and supply B share one GND. SPI, I2C and the control lines need a common reference.",
    "2. Pi off by default: R3 holds Q2's gate low, so Q1 is off. GPIO4 high (power on) turns Q2 on, which turns Q1 on.",
    "3. Q1 is a high-side P-FET (AO3401A). Q2 is an N-FET that level-shifts the 3.3 V GPIO to the 5 V gate drive.",
    "4. Pi I2C pins are 3.3 V. 100 ohm in series, 4.7k pull-ups to +3V3 on the S3 side. Unverified on the board.",
    "5. The USB-C cable between the S3 and the Pi carries data only. Check the S3 board's VBUS path before connecting.",
    "6. Pin numbers are first choices (see the firmware headers). The I2C master is not yet in the firmware.",
    "7. Decoupling (10 uF + 100 nF) on each supply and each board, not drawn.",
]
for i, n in enumerate(notes):
    text(60, 880 + i * 17, n, size=12, bold=(i == 0), color="#333")

add('</svg>')

here = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(here, "rig.svg"), "w") as f:
    f.write("\n".join(out) + "\n")
print("wrote", os.path.join(here, "rig.svg"))
