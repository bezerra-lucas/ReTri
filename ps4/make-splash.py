#!/usr/bin/env python3
# Generate the native PS4 launch image without shipping game assets.
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont, ImageOps

fonts = Path(__file__).resolve().parents[1] / "third_party" / "fonts" / "DejaVu"
title_font = ImageFont.truetype(str(fonts / "DejaVuSans-Bold.ttf"), 128)
loading_font = ImageFont.truetype(str(fonts / "DejaVuSans.ttf"), 42)
gradient = Image.linear_gradient("L").resize((1920, 1080))
image = ImageOps.colorize(gradient, "#0e1c2c", "#1b3748")

draw = ImageDraw.Draw(image)
draw.text((960, 495), "ReTri", font=title_font, fill="#f0f5fa", anchor="mm")
draw.text((960, 622), "Carregando…", font=loading_font, fill="#c4d8e3", anchor="mm")
image.save(sys.argv[1], format="PNG", optimize=True)
