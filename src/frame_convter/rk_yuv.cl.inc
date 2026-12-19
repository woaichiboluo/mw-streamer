R"CLC(
// Constants are folded when building each matrix/range/layout variant.
// Compute in Q14. Four luma samples share one averaged UV pair.
#ifdef BT601
#define KR 0.299f
#define KB 0.114f
#else
#define KR 0.2126f
#define KB 0.0722f
#endif
#define KG (1.f - KR - KB)
#if defined(P010) || defined(NV15)
#define SCALE 4
#else
#define SCALE 1
#endif
#define MAX_CODE (256 * SCALE - 1)
#define CENTER (128 * SCALE)
#ifdef FULL_RANGE
#define Y_MIN 0
#define Y_RANGE MAX_CODE
#define UV_RANGE MAX_CODE
#else
#define Y_MIN (16 * SCALE)
#define Y_RANGE (219 * SCALE)
#define UV_RANGE (224 * SCALE)
#endif
#define Q14(value) ((int)((value) * 16384.f + 0.5f))

inline int2 load_pair(global const uchar* row, int x) {
#if defined(NV15)
  global const uchar* p = row + (x * 5 / 4);
  int bits = (p[0] | (p[1] << 8) | (p[2] << 16)) >> ((x & 2) * 2);
  return (int2)(bits, bits >> 10) & 1023;
#elif defined(P010)
  return convert_int2(vload2(x / 2, (global const ushort*)row)) >> 6;
#else
  return convert_int2(vload2(0, row + x));
#endif
}

inline uchar3 decode(int y, int3 chroma) {
  int scaled = Q14(255.f / Y_RANGE) * (y - Y_MIN);
  return convert_uchar3_sat((scaled + chroma + 8192) >> 14);
}

kernel void from_yuv(global uchar* bgr, int step, int offset,
                     global const uchar* src, int pitch, int uv_offset, int width) {
  int x = get_global_id(0) * 2, y = get_global_id(1) * 2;
  int2 uv = load_pair(src + uv_offset + (y / 2) * pitch, x) - CENTER;
  int blue = Q14(510.f * (1.f - KB) / UV_RANGE);
  int red = Q14(510.f * (1.f - KR) / UV_RANGE);
  int gu = Q14(510.f * KB * (1.f - KB) / (KG * UV_RANGE));
  int gv = Q14(510.f * KR * (1.f - KR) / (KG * UV_RANGE));
  int3 chroma = (int3)(blue * uv.x, -gu * uv.x - gv * uv.y, red * uv.y);
  for (int i = 0; i < 2; ++i) {
    int2 luma = load_pair(src + (y + i) * pitch, x);
    global uchar* dst = bgr + offset + (y + i) * step + x * 3;
    vstore3(decode(luma.x, chroma), 0, dst);
    vstore3(decode(luma.y, chroma), 1, dst);
  }
}

inline int encode_y(int3 c) {
  int b = Q14(KB * Y_RANGE / 255.f);
  int g = Q14(KG * Y_RANGE / 255.f);
  int r = Q14(KR * Y_RANGE / 255.f);
  return Y_MIN + ((b * c.x + g * c.y + r * c.z + 8192) >> 14);
}

inline int2 encode_uv(int3 sum) {
  int scale = Q14(UV_RANGE / 510.f);
  int ur = Q14(KR * UV_RANGE / (510.f * (1.f - KB)));
  int vb = Q14(KB * UV_RANGE / (510.f * (1.f - KR)));
  int u = scale * (sum.x - sum.y) - ur * (sum.z - sum.y);
  int v = scale * (sum.z - sum.y) - vb * (sum.x - sum.y);
  return clamp(CENTER + (((int2)(u, v) + 32768) >> 16), 0, MAX_CODE);
}

#ifdef NV15
#define PAIRS 2
#else
#define PAIRS 1
#endif

// A single work item writes both pairs of a packed NV15 group. Adjacent
// pairs share byte 2, so independent 2x2 writers would race.
inline void store_group(global uchar* row, int x, int width, int4 c) {
#ifdef NV15
  global uchar* p = row + x / 4 * 5;
  p[0] = c.x;
  p[1] = (c.x >> 8) | (c.y << 2);
  p[2] = (c.y >> 6) | (c.z << 4);
  if (x + 2 < width) {
    p[3] = (c.z >> 4) | (c.w << 6);
    p[4] = c.w >> 2;
  }
#elif defined(P010)
  vstore2(convert_ushort2(c.xy << 6), x / 2, (global ushort*)row);
#else
  vstore2(convert_uchar2_sat(c.xy), 0, row + x);
#endif
}

kernel void to_yuv(global const uchar* bgr, int step, int offset,
                   global uchar* dst, int pitch, int uv_offset, int width) {
  int x = get_global_id(0) * (2 * PAIRS), y = get_global_id(1) * 2;
  int4 first = (int4)(0), second = (int4)(0), uv = (int4)(0);
  for (int j = 0; j < PAIRS; ++j) {
    if (x + j * 2 >= width) break;
    global const uchar* p = bgr + offset + y * step + (x + j * 2) * 3;
    int3 a = convert_int3(vload3(0, p)), b = convert_int3(vload3(1, p));
    int3 c = convert_int3(vload3(0, p + step)), d = convert_int3(vload3(1, p + step));
    int2 color = encode_uv(a + b + c + d);
    int2 top = (int2)(encode_y(a), encode_y(b));
    int2 bottom = (int2)(encode_y(c), encode_y(d));
    if (j == 0) {
      first.xy = top;
      second.xy = bottom;
      uv.xy = color;
    } else {
      first.zw = top;
      second.zw = bottom;
      uv.zw = color;
    }
  }
  store_group(dst + y * pitch, x, width, first);
  store_group(dst + (y + 1) * pitch, x, width, second);
  store_group(dst + uv_offset + (y / 2) * pitch, x, width, uv);
}
)CLC"
