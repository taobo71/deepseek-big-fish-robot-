#!/usr/bin/env python3
"""把角色 PNG 转成 LVGL ARGB8888 图像数组（C 源文件）

用 ARGB8888 而不是 RGB565A8：每像素 4 字节，字节序 B,G,R,A（LVGL lv_color32_t），
布局无歧义，避免 RGB565A8 里 color/alpha 分块顺序与 stride 推断出错。

用法：gen_pet_art.py <输出 C 文件> <frame0.png> <frame1.png> ...
图片高度统一缩放到 H，宽度按等比，宽高必须一致（取 frame0 的宽度）。
"""
from PIL import Image
import sys

OUT_C = sys.argv[1]
SRC = sys.argv[2:]
H = 200


def load(path):
    im = Image.open(path).convert("RGBA")
    w = int(round(im.width * H / im.height))
    return im.resize((w, H), Image.LANCZOS)


def to_argb8888(im):
    W, HH = im.size
    px = im.load()
    data = bytearray(W * HH * 4)
    for y in range(HH):
        for x in range(W):
            r, g, b, a = px[x, y]
            i = (y * W + x) * 4
            data[i] = b
            data[i + 1] = g
            data[i + 2] = r
            data[i + 3] = a
    return bytes(data), W, HH


def emit(name, data, w, h, f):
    f.write(f"static const uint8_t {name}_map[{len(data)}] = {{\n")
    line = []
    for i, v in enumerate(data):
        line.append(f"0x{v:02X}")
        if len(line) == 24:
            f.write(",".join(line) + ",\n")
            line = []
    if line:
        f.write(",".join(line) + ",\n")
    f.write("};\n\n")
    f.write(f"const lv_image_dsc_t {name} = {{\n")
    f.write("    .header = {\n")
    f.write("        .magic = LV_IMAGE_HEADER_MAGIC,\n")
    f.write("        .cf = LV_COLOR_FORMAT_ARGB8888,\n")
    f.write("        .flags = 0,\n")
    f.write(f"        .w = {w},\n")
    f.write(f"        .h = {h},\n")
    f.write(f"        .stride = {w * 4},\n")
    f.write("        .reserved_2 = 0,\n")
    f.write("    },\n")
    f.write(f"    .data_size = {len(data)},\n")
    f.write(f"    .data = {name}_map,\n")
    f.write("};\n\n")


def main():
    names = []
    with open(OUT_C, "w") as f:
        f.write('// 自动生成，请勿手改。源图见 tools/gen_pet_art.py\n')
        f.write('#include "pet_art.h"\n\n')
        for i, path in enumerate(SRC):
            im = load(path)
            data, w, h = to_argb8888(im)
            name = f"pet_art_{i}"
            names.append(name)
            emit(name, data, w, h, f)
            print(name, w, h, len(data))
        f.write("const lv_image_dsc_t* PetArtFrame(int idx) {\n")
        f.write("    switch (idx) {\n")
        for i, n in enumerate(names):
            f.write(f"        case {i}: return &{n};\n")
        f.write(f"        default: return &{names[0]};\n")
        f.write("    }\n}\n\n")
        f.write("const uint8_t* PetArtFrameData(int idx) {\n")
        f.write("    switch (idx) {\n")
        for i, n in enumerate(names):
            f.write(f"        case {i}: return {n}_map;\n")
        f.write(f"        default: return {names[0]}_map;\n")
        f.write("    }\n}\n\n")
        f.write("int PetArtFrameCount() { return %d; }\n" % len(names))
    print("written", OUT_C)


if __name__ == "__main__":
    main()
