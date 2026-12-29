#!/usr/bin/env python3
# 生成三个角色贴纸（140x140 透明底）：大肥鱼 / 小智(机甲版) / 豆包姐姐(像素化)
import math
from PIL import Image, ImageDraw, ImageFilter

S = 4          # 超采样倍数
W = 140        # 目标尺寸


def new_canvas():
    return Image.new("RGBA", (W * S, W * S), (0, 0, 0, 0))


def down(img):
    return img.resize((W, W), Image.LANCZOS)


def gradient_ellipse(img, box, c_top, c_bottom):
    """在 box 内画一个纵向渐变的椭圆"""
    x0, y0, x1, y1 = box
    w = int(x1 - x0)
    h = int(y1 - y0)
    grad = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    px = grad.load()
    for y in range(h):
        t = y / max(1, h - 1)
        r = int(c_top[0] + (c_bottom[0] - c_top[0]) * t)
        g = int(c_top[1] + (c_bottom[1] - c_top[1]) * t)
        b = int(c_top[2] + (c_bottom[2] - c_top[2]) * t)
        for x in range(w):
            px[x, y] = (r, g, b, 255)
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).ellipse([0, 0, w - 1, h - 1], fill=255)
    layer = Image.new("RGBA", img.size, (0, 0, 0, 0))
    layer.paste(grad, (int(x0), int(y0)), mask)
    img.alpha_composite(layer)


def outline_ellipse(d, box, color, width):
    for i in range(width):
        d.ellipse([box[0] - i, box[1] - i, box[2] + i, box[3] + i], outline=color)


# ---------------- 大肥鱼 ----------------
def make_fish():
    img = new_canvas()
    d = ImageDraw.Draw(img)

    # 尾巴
    tail = [(58 * S, 76 * S), (18 * S, 40 * S), (16 * S, 78 * S), (20 * S, 116 * S)]
    d.polygon(tail, fill=(30 * 1, 130, 190, 255), outline=(12, 62, 96, 255))
    # 背鳍
    d.polygon([(66 * S, 38 * S), (76 * S, 16 * S), (92 * S, 34 * S)], fill=(30, 130, 190, 255),
              outline=(12, 62, 96, 255))
    # 腹鳍
    d.polygon([(84 * S, 100 * S), (96 * S, 122 * S), (70 * S, 112 * S)], fill=(30, 130, 190, 255),
              outline=(12, 62, 96, 255))

    # 身体
    body = (44 * S, 34 * S, 126 * S, 112 * S)
    gradient_ellipse(img, body, (70, 200, 240), (20, 120, 180))
    d = ImageDraw.Draw(img)
    for i in range(3):
        d.ellipse([body[0] - i, body[1] - i, body[2] + i, body[3] + i], outline=(12, 60, 95, 255))

    # 高光
    hi = Image.new("RGBA", img.size, (0, 0, 0, 0))
    ImageDraw.Draw(hi).ellipse([(56 * S, 46 * S), (104 * S, 70 * S)], fill=(255, 255, 255, 70))
    img.alpha_composite(hi)

    # 眼睛
    d = ImageDraw.Draw(img)
    for ex in (74, 108):
        d.ellipse([(ex - 13) * S, 56 * S, (ex + 13) * S, 82 * S], fill=(255, 255, 255, 255),
                  outline=(12, 60, 95, 255))
        d.ellipse([(ex - 7) * S, 63 * S, (ex + 7) * S, 77 * S], fill=(16, 20, 32, 255))
        d.ellipse([(ex - 3) * S, 65 * S, (ex + 2) * S, 70 * S], fill=(255, 255, 255, 255))

    # 腮红
    blush = Image.new("RGBA", img.size, (0, 0, 0, 0))
    bd = ImageDraw.Draw(blush)
    bd.ellipse([(60 - 12) * S, 90 * S, (60 + 12) * S, 100 * S], fill=(255, 140, 160, 110))
    bd.ellipse([(112 - 12) * S, 90 * S, (112 + 12) * S, 100 * S], fill=(255, 140, 160, 110))
    img.alpha_composite(blush)

    # 嘴
    d = ImageDraw.Draw(img)
    d.arc([(84 * S), (88 * S), (104 * S), (104 * S)], 20, 160, fill=(140, 40, 60, 255), width=3 * S)

    return down(img)


# ---------------- 小智（机甲版，成熟不呆） ----------------
def make_robot():
    img = new_canvas()
    d = ImageDraw.Draw(img)

    # 天线
    d.line([(70 * S, 26 * S), (70 * S, 44 * S)], fill=(120, 220, 255, 255), width=3 * S)
    d.ellipse([(65 * S, 14 * S), (75 * S, 24 * S)], fill=(150, 235, 255, 255),
              outline=(30, 90, 120, 255))

    # 头（圆角矩形 + 金属渐变）
    head = Image.new("RGBA", img.size, (0, 0, 0, 0))
    hd = ImageDraw.Draw(head)
    box = [(30 * S), (40 * S), (110 * S), (118 * S)]
    hd.rounded_rectangle(box, radius=26 * S, fill=(44, 56, 76, 255))
    # 顶部高光
    hd.rounded_rectangle([(36 * S), (44 * S), (104 * S), (66 * S)], radius=14 * S,
                         fill=(66, 82, 108, 255))
    img.alpha_composite(head)
    d = ImageDraw.Draw(img)
    d.rounded_rectangle(box, radius=26 * S, outline=(18, 24, 34, 255), width=3 * S)

    # 面罩 + 双眼
    visor = (38 * S, 62 * S, 102 * S, 96 * S)
    d.rounded_rectangle(visor, radius=12 * S, fill=(10, 24, 34, 255), outline=(70, 200, 255, 255),
                        width=2 * S)
    d.ellipse([(50 * S), (70 * S), (62 * S), (88 * S)], fill=(140, 245, 255, 255))
    d.ellipse([(78 * S), (70 * S), (90 * S), (88 * S)], fill=(140, 245, 255, 255))

    # 发光
    glow = Image.new("RGBA", img.size, (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.rounded_rectangle(visor, radius=12 * S, fill=(60, 190, 255, 40))
    glow = glow.filter(ImageFilter.GaussianBlur(6 * S))
    img.alpha_composite(glow)

    # 胸甲 + 指示灯
    d = ImageDraw.Draw(img)
    d.polygon([(46 * S, 120 * S), (94 * S, 120 * S), (104 * S, 140 * S), (36 * S, 140 * S)],
              fill=(40, 52, 72, 255), outline=(18, 24, 34, 255))
    d.ellipse([(66 * S, 124 * S), (74 * S, 132 * S)], fill=(120, 240, 200, 255))

    return down(img)


# ---------------- 豆包姐姐（贴纸风） ----------------
def make_doubao():
    img = new_canvas()
    d = ImageDraw.Draw(img)

    hair = (58, 46, 74, 255)
    hair_hi = (96, 78, 122, 255)
    skin = (255, 219, 196, 255)
    hoodie = (98, 128, 255, 255)
    hoodie_dk = (66, 92, 206, 255)

    # 后发（整块）
    d.ellipse([(18 * S), (10 * S), (122 * S), (132 * S)], fill=hair)
    # 丸子头
    d.ellipse([(6 * S), (2 * S), (40 * S), (36 * S)], fill=hair_hi, outline=hair)
    d.ellipse([(100 * S), (2 * S), (134 * S), (36 * S)], fill=hair_hi, outline=hair)
    # 脸
    d.ellipse([(34 * S), (30 * S), (106 * S), (112 * S)], fill=skin)
    # 身体（卫衣）
    d.rounded_rectangle([(28 * S), (110 * S), (112 * S), (140 * S)], radius=10 * S, fill=hoodie)
    d.rounded_rectangle([(28 * S), (110 * S), (112 * S), (118 * S)], radius=6 * S, fill=hoodie_dk)
    # 领口
    d.polygon([(56 * S, 110 * S), (84 * S, 110 * S), (70 * S, 122 * S)], fill=(238, 244, 255, 255))

    # 刘海（带碎发层次）
    bangs = Image.new("RGBA", img.size, (0, 0, 0, 0))
    bd = ImageDraw.Draw(bangs)
    bd.ellipse([(28 * S), (18 * S), (112 * S), (66 * S)], fill=hair)
    bd.polygon([(30 * S, 40 * S), (110 * S, 40 * S), (110 * S, 50 * S),
                (96 * S, 60 * S), (84 * S, 48 * S), (70 * S, 60 * S),
                (56 * S, 48 * S), (44 * S, 58 * S), (30 * S, 50 * S)], fill=hair)
    # 两侧发绺
    bd.ellipse([(24 * S), (48 * S), (44 * S), (106 * S)], fill=hair)
    bd.ellipse([(96 * S), (48 * S), (116 * S), (106 * S)], fill=hair)
    img.alpha_composite(bangs)
    # 重新盖上脸部（避免刘海糊住五官）
    d = ImageDraw.Draw(img)
    d.ellipse([(38 * S), (34 * S), (102 * S), (110 * S)], fill=skin)
    d.ellipse([(40 * S), (30 * S), (100 * S), (52 * S)], fill=(0, 0, 0, 0))

    d = ImageDraw.Draw(img)
    # 眼睛
    for ex in (56, 84):
        d.ellipse([(ex - 12) * S, 62 * S, (ex + 12) * S, 88 * S], fill=(255, 255, 255, 255),
                  outline=(52, 40, 66, 255))
        d.ellipse([(ex - 6) * S, 70 * S, (ex + 6) * S, 84 * S], fill=(36, 28, 52, 255))
        d.ellipse([(ex - 3) * S, 71 * S, (ex + 1) * S, 75 * S], fill=(255, 255, 255, 255))

    # 腮红
    blush = Image.new("RGBA", img.size, (0, 0, 0, 0))
    bd = ImageDraw.Draw(blush)
    bd.ellipse([(38 * S), 90 * S, (54 * S), 100 * S], fill=(255, 150, 160, 120))
    bd.ellipse([(86 * S), 90 * S, (102 * S), 100 * S], fill=(255, 150, 160, 120))
    img.alpha_composite(blush)

    # 嘴
    d = ImageDraw.Draw(img)
    d.arc([(62 * S), (90 * S), (78 * S), (102 * S)], 20, 160, fill=(190, 80, 100, 255), width=2 * S)

    return down(img)


def main():
    fish = make_fish()
    robot = make_robot()
    doubao = make_doubao()

    sheet = Image.new("RGBA", (W * 3 + 40, W + 20), (12, 16, 24, 255))
    for i, im in enumerate([robot, fish, doubao]):
        sheet.alpha_composite(im, (10 + i * (W + 10), 10))
    sheet.convert("RGB").save("/tmp/pets_preview.png")

    fish.save("/tmp/pet_fish.png")
    robot.save("/tmp/pet_robot.png")
    doubao.save("/tmp/pet_doubao.png")
    print("generated")


if __name__ == "__main__":
    main()
