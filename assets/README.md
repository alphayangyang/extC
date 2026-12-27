# extC artwork

Run `make logo` at the repository root on Linux with `libcairo.so.2` installed.
The [extC program](source/logo.extc) loads Cairo dynamically through `std::dl`.
The letters and braces use vector paths, so the generator needs no fonts,
Cairo headers or image editing tools. Normal compiler builds do not load Cairo.

| Variant | Vector | PNG |
|---|---|---|
| Dark tile | [SVG](logo-dark.svg) | [512 px](logo.png) |
| Light tile | [SVG](logo-light.svg) | [512 px](logo-light.png) |
| Transparent lettering for dark backgrounds | [SVG](logo.svg) | |
| Small icon | [SVG](icon.svg) | [64 px](icon.png) |

The reference files were generated with Cairo 1.18.4. Different Cairo
versions can serialize equivalent paths differently.
