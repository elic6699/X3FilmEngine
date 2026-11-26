# `engine/resources_product/` — the product's own data

These files are SpektraLab's, not spektrafilm's. `engine/resources/` is spektrafilm's baked output
(28 profiles, CC BY-SA 4.0, unmodified) and stays that way. The profiles in this directory are
product-authored, with one recorded exception: `profiles/kodak_ektachrome_100vs.json` is a
CC BY-SA 4.0 derivative of the spektrafilm Ektachrome E100 profile, because its Hanatos
spectral-adaptation parameters and inferred layered-transport construction are inherited from
that profile. The exception is described below;
keeping the two directories apart still keeps the provenance of every other file true.

| File | What it is | Built from |
|---|---|---|
| `profiles/kodak_tri_x_400.json` | Kodak Tri-X 400 (400TX), 135, D-76 to contrast index 0.56. One panchromatic emulsion written identically into the schema's three channels, neutral silver (`channel_model: "bw"`). | Kodak publication F-4017 (Feb 2016): spectral sensitivity and characteristic curves digitised from the PDF's vector paths. |
| `profiles/kodak_tmax_100.json` | Kodak T-Max 100 (100TMX), D-76 small tank to contrast index 0.56 (6.2 min). Same construction as Tri-X. | Kodak publication F-4016 (June 2018): spectral sensitivity and characteristic curves digitised from the PDF's vector paths. |
| `profiles/fujifilm_neopan_acros_100_ii.json` | Fujifilm Neopan 100 Acros II, 135, D-76 at the sheet's own 7¼ min (contrast index 0.57). Same construction. | FUJIFILM data sheet AF3-0258E: the charts are 300 dpi images in the PDF, traced at 600 dpi. The "spectrogram to daylight (5400K)" has a 5400 K black body divided out. |
| `profiles/ilford_hp5_plus_400.json` | Ilford HP5 Plus 400, ILFOTEC HC 1+31 for 6½ min (the one curve the sheet plots; contrast index 0.60). Same construction. The sheet's exposure axis is relative: the film is taken to have exactly its rated speed. | HARMAN technology Ltd, "HP5 PLUS Technical Information" (Nov 2018): raster charts, traced at 600 dpi. The "wedge spectrogram to tungsten light (2850K)" is taken as drawn, the reading that reproduces the daylight filter factors Ilford publishes for HP5 Plus (its motion-picture fact sheet). |
| `profiles/ilford_multigrade_iv_rc.json` | Ilford Multigrade IV RC, a variable-contrast silver paper: three emulsions, one per channel. A feasibility fit. | HARMAN technology Ltd, "MULTIGRADE RC PAPERS Technical Information" (June 2019): curve family traced from raster charts, ISO R / P tables. |
| `profiles/cinestill_800t.json` | CineStill 800T: Kodak Vision3 500T with its rem-jet removed. An **alias** (`"derived_from": "kodak_vision3_500t"`): no data of its own, only `info` keys (name, `use: still`, `antihalation: no`) laid over the base's at load time. | Nothing copied: the engine reads `engine/resources/profiles/kodak_vision3_500t.json` unmodified. The halation it selects is the engine's own back-reflection model (`halation_psf.hpp`). |
| `profiles/kodak_ektachrome_100vs.json` | Kodak Ektachrome E100VS, ISO 100 daylight E-6 transparency, RMS 11. A colour positive profile: characteristic curves, spectral sensitivity and C/M/Y dye densities from E-163; the midscale neutral plate follows the E100 scale; interlayer/coupler and halation parameters are inferred from the E-6 family. The engine's E100VS DIR-coupler strength is an estimate from the public colour-amplifying-layer description in D. L. Long, SMPTE Journal 110(4), 2001. | Kodak publication E-163 (September 2005), curves digitised from the PDF's vector paths. **CC BY-SA 4.0 derivative** of `engine/resources/profiles/kodak_ektachrome_100.json`: the Hanatos spectral-adaptation window/surface parameters and the inferred layered-transport construction are inherited from that profile. Attribute spektrafilm by Andrea Volpato, CC BY-SA 4.0, and note the modification. |
| `paper_grades.json` | Multigrade filter 00–5 → `m_filter_neutral`, `y_filter_neutral`, `print_exposure`. The pack is the paper's; it was fitted on Tri-X and prints the other three films' mid-grey at the same density (`bw_checks.py`). | Fitted and then measured on engine renders. |
| `neutral_print_filters.json` | The filter-2 pack for (Multigrade IV RC, TH-KG3) and each of the four films, in the shape of `engine/resources/neutral_print_filters.json`. | The same fit. |

What is taken from the sheets and what is assumed is tagged inside each profile's `metadata` and
written up in `research/black-and-white-tri-x.md` and `research/black-and-white-three-more-films.md`.

`kodak_ektachrome_100vs.json` is the one profile here that is also a derivative of spektrafilm's
work: its Hanatos spectral-adaptation parameters and inferred layered-transport construction are
inherited from `engine/resources/profiles/kodak_ektachrome_100.json`. It remains CC BY-SA 4.0 and carries the
spektrafilm attribution and modification note in its own `metadata` block. Its measured curves,
sensitivities and dye densities were digitised directly from Kodak E-163; its base density is a
neutral 0.17 estimate; its interlayer/coupler and halation fields are E-6-family estimates, not
published E100VS measurements. The engine's E100VS DIR-coupler strength is also an estimate: the
public SMPTE paper by D. L. Long (2001) names E100VS as one of the films using the color-amplifying
layer technology but does not publish the coefficients, so `params.cpp` uses 1.5x the positive-film
default inhibition. The other profiles in this directory are product-authored and do not derive from
an upstream profile array.
"Kodak", "Tri-X", "T-Max", "Fujifilm", "Neopan", "Acros", "Ilford", "HP5" and "Multigrade" are
their owners' trademarks; the names say which published data a profile was built from.

**In the macOS app, every build since 1.3.3** (2026-10-09; Debug only before that). The engine loads a profile from
`<resources>/profiles/<stock>.json`, so `engine/build.sh bundle` copies these profiles and this
notice into the app's `Resources/engine/`; the app lists them only where
`FeatureFlags.blackAndWhite` is on. `engine/tests/bw_checks.py` renders them from a scratch
resources directory that overlays this one on `engine/resources/`. The engine does not read `paper_grades.json` or this
directory's `neutral_print_filters.json`; a caller sends the pack on the wire.
