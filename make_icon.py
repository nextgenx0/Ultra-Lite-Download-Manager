# Builds litedl.ico from the supplied icon.png (transparent edges trimmed, all Windows sizes).
from PIL import Image
im = Image.open("icon.png").convert("RGBA")
im = im.crop(im.getbbox())
side = max(im.size); sq = Image.new("RGBA", (side, side)); sq.paste(im, ((side - im.width) // 2, (side - im.height) // 2))
sizes = [16, 20, 24, 32, 40, 48, 64, 256]
imgs = [sq.resize((s, s), Image.LANCZOS) for s in sizes]
imgs[-1].save("litedl.ico", sizes=[(s, s) for s in sizes], append_images=imgs[:-1])
