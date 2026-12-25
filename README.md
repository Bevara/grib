# grib
This filter draws the first weather field of a GRIB file, edition 1 or 2 (.grib2, .grb2, .grib, .grb), through the viridis colour map, north up on a latitude and longitude grid and along the axes of the grid on a projected one. The colours go from the 2nd to the 98th percentile of the values; missing values are grey.

## What is drawn

The first field of the file that can be decoded. The ones before it that cannot
are named in the log, with the number of the template that is not read.

- **Orientation**: the north at the top, whatever the scanning mode, and from west
  to east starting at the first longitude of the grid: a grid from 0 to 360 degrees
  has the Greenwich meridian on its left edge. A projected grid (Mercator, polar
  stereographic, Lambert) is drawn along its own axes, without reprojection; no
  coastline is added.
- **Colours**: viridis, from the 2nd to the 98th percentile of the values that are
  present, or from the lowest to the highest when these two are the same, as in a
  field of rain that is zero nearly everywhere. A field with a single value gets
  the middle of the map. Missing values are grey (128, 128, 128).
- **Size**: one pixel per point. Grids of less than 512 points are enlarged by a
  whole factor, those of more than 4096 keep one row and one column out of a whole
  number.

## What is read

| | Read | Not read |
|---|---|---|
| Edition 2, grids | latitude and longitude (3.0), Mercator (3.10), polar stereographic (3.20), Lambert conformal (3.30), Gaussian (3.40) | rotated or stretched grids, reduced grids, unstructured grids, spherical harmonics |
| Edition 2, packings | simple (5.0), complex (5.2), complex with spatial differencing of the first or second order (5.3), both with their missing values, IEEE floating point of 32 and 64 bits (5.4), JPEG 2000 (5.40), PNG (5.41), CCSDS (5.42) | run length (5.200), spectral packings, the trial numbers 5.40000 and 5.40010 |
| Edition 1, grids | latitude and longitude, Mercator, Lambert conformal, Gaussian, polar stereographic | the same as above, grids known by their number only |
| Edition 1, packings | simple | second-order, spherical harmonics |
| Bitmaps | in the message, or the one of a previous field of the same message | predefined by a centre |
| Scanning modes | the sixteen combinations of the first four flags | staggered rows |

A grid may have up to 33,554,432 points. A file is taken from its extension
(`grib2`, `grb2`, `grib`, `grb`) or from its first bytes, whatever the type the
server gives; the heading of a bulletin before the message is skipped.

## Checks

The values were compared with those of ecCodes 2.50, before any colour, for the
signals of the test - each packing, scanning mode and grid above -, for 46 of the
files of the ecCodes tests, and for fields of the GFS, HRRR, MRMS and ECMWF
models: the same points are missing, and no value differs by more than the
rounding of a double (2e-16 of the largest value). ecCodes does not apply the flag
of alternate rows to latitude and longitude grids: that flag was compared on a
Lambert grid, where it does.

The pictures were compared with those computed by numpy and matplotlib's viridis
from the values of ecCodes: the same, but for the few points that fall exactly
between two of the 256 colours, which may get the next one.

## Libraries

- [OpenJPEG](https://www.openjpeg.org/) 2.5.0, `lib/libopenjp2.a`, unmodified.
  `grib_draw.c` replaces its allocator, to bound what a damaged file can ask for.
- [libaec](https://gitlab.dkrz.de/k202009/libaec) 1.1.6, `lib/libaec.a`, unmodified.
- zlib, through Emscripten's port, for PNG.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute grib_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
