// Asset catalog (.car / BOMStore) rendition decoder — Agent 2 (Goal 2).
// Decodes bitmap renditions (KCBC/LZFSE, compression type 4) out of Assets.car
// files so UIImage imageNamed: can resolve real guest artwork. Format derived by
// reverse engineering (validated pixel-perfect in build/car_proto/*.py).
#pragma once

#include <cstdint>

namespace app_car {

struct CarImage {
    uint8_t* pixels;   // malloc'd, one row of w*bytes_per_pixel per line (row padding stripped)
    int w, h;          // rendition pixel size
    int scale;         // scale in percent (100/200/300)
    int bpp;           // bytes per pixel of `pixels`
    uint32_t pixfmt;   // guest FourCC of the source rendition (LE bytes as stored)
};

// Load one .car file. Returns the number of renditions registered, or -1 on error.
int load(const char* car_path);

// Convenience for the guest bundle layout: loads <dir>/Assets.car plus every
// <dir>/*.bundle/Assets.car found. Returns total renditions registered.
int load_bundle_dir(const char* dir);

// Find a rendition by asset name ("button-5" matches "button-5.png"/"@2x/@3x"
// variants). scale_hint picks the rendition closest to the requested scale
// (0 = any, best/largest match). The returned image is owned by the cache;
// do not free it. Returns nullptr when the name has no decodable bitmap
// rendition (color wells, SVG, HEIF/DWAR data are not decoded here).
const CarImage* image_named(const char* name, int scale_hint);

// The bytes of a data set (NSDataAsset), owned by the cache; nullptr when the catalog has none of that name.
const uint8_t* data_named(const char* name, uint32_t* length);

// Release everything (called once at shutdown).
void shutdown();

} // namespace app_car