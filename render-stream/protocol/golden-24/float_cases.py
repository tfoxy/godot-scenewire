"""Independent quantization cases with IEEE-754 inputs and expected straight RGBA8."""


def float_vectors():
    rows = [
        ('rf-specials', 'RF', 20, 1, '00000000000000800000803f0000003fcdcc4c3e8180803b8180003b7f7f7f3fcc657f3f00000040000060c000e07f470000807f000080ff0000c07f6042a20db53e003b0000803e0000403f77be7f3f', '000000ff000000ffff0000ff800000ff330000ff010000ff010000ffff0000fffe0000ffff0000ff000000ffff0000ffff0000ff000000ff000000ff000000ff000000ff400000ffbf0000ffff0000ff'),
        ('rgf', 'RGF', 2, 1, '0000003f0000803f0000e040000080bf', '80ff00ffff0000ff'),
        ('rgbf', 'RGBF', 2, 1, '000000000000003f0000c07f0000803e0000403f00000040', '008000ff40bfffff'),
        ('rgbaf', 'RGBAF', 2, 1, 'cdcc4c3e00008040000000000000003f0000803f00000000cdcccc3d6666663f', '33ff0080ff001ae6'),
        ('rh-specials', 'RH', 14, 1, '00000080003c003800bcff7b01000004007c00fc007e5535662e003b', '000000ff000000ffff0000ff800000ff000000ffff0000ff000000ff000000ffff0000ff000000ff000000ff550000ff190000ffdf0000ff'),
        ('rgh', 'RGH', 2, 1, '003c00bc00380000', 'ff0000ff800000ff'),
        ('rgbh', 'RGBH', 2, 1, '003c0038007c0000553500fe', 'ff80ffff005500ff'),
        ('rgbah', 'RGBAH', 2, 1, '0038003c000000380034003a003b0040', '80ff008040bfdfff'),
    ]
    return dict(schema="render-stream-24-float-quantize/1", vectors=[
        dict(name=name, format=fmt, width=w, height=h, data_hex=data, rgba_hex=rgba)
        for name, fmt, w, h, data, rgba in rows
    ])
