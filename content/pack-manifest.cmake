# pack-manifest.cmake — third-party sources for the optional content pack (#179)
#
# This file is read ONLY when a build opts in with -DYSE_FETCH_CONTENT_PACK=ON.
# It never affects a default build. YSE_CONTENT_PACK_SELECT says which rows are
# fetched, by NAME; its default is the group 'starter'. cmake/YseContentPack.cmake
# defines the two kinds of row before it includes this file:
#
#   yse_content_source()      a complete library, as one archive. The group 'all'
#                             is all of these.
#   yse_content_instrument()  one instrument of a library, file by file, with its
#                             hashes in pins/NAME.sha256. STARTER puts it in the
#                             group 'starter'.
#
# Both put a library's files at the same paths under ${YSE_CONTENT_PACK_DIR}/DEST.
#
# Every source is a fixed version, and what is downloaded must match its pinned
# SHA-256 or the configure stops. Compute a hash from the real download; never
# invent one. content/tools/pin_instrument.py writes the pins of an instrument.
#
# Every row below is mirrored, with its license, in the repo-root CONTENT-LICENSES.md.

# The sample libraries keep their .sfz files on a branch of their own (SFZ, sfz);
# master has the samples only. These are commits on those branches.
set(_vsco2 "6dd651d55dde97fd4028699be9d4481f26917891")
set(_vcsl  "dfcf4a4918771eee884b96ad4493de82ef84daf6")

# ── Wavetables ────────────────────────────────────────────────────────────────
yse_content_source(
  NAME    akwf
  URL     "https://github.com/KristofferKarlAxelEkstrand/AKWF-FREE/archive/8de90bf94376670947369e69de0af6b9fbd19286.zip"
  SHA256  "7bf0a2efe5ef2d105a62b36d721929993dd2404b3a3403845e1aa55eb46fed8a"
  DEST    "wavetables/akwf"
  LICENSE "CC0-1.0"
)

# ── Sampled instruments: complete libraries ───────────────────────────────────
yse_content_source(
  NAME    vsco2-ce                 # 75 instruments, 3.2 GB on disk
  URL     "https://github.com/sgossner/VSCO-2-CE/archive/${_vsco2}.zip"
  SHA256  "e567710d4f526bc265b5829243e45bc6f9704597f26f2f58129fed35674db655"
  DEST    "sfz/vsco2"
  LICENSE "CC0-1.0"
)
yse_content_source(
  NAME    vcsl                     # 183 instruments, 6.2 GB on disk
  URL     "https://github.com/sgossner/VCSL/archive/${_vcsl}.zip"
  SHA256  "bdbf27c8842c200a665467b83255910ac89c330f78b8ae1fc241d244a7392bbc"
  DEST    "sfz/vcsl"
  LICENSE "CC0-1.0"
)
yse_content_source(
  NAME    salamander
  URL     "https://archive.org/download/SalamanderGrandPianoV3/SalamanderGrandPianoV3_44.1khz16bit.tar.bz2"
  SHA256  "fe595c7722b70860e6377f82948d1c0cfcf27ecebf500dc79534408a78a62892"
  DEST    "sfz/salamander"
  LICENSE "CC-BY-3.0"              # ATTRIBUTION-Salamander.txt ships with the pack
)
# freepats-selection — DISABLED (#367): no working CC0 URL. The old placeholder
# (https://freepats.zenvoid.org/sf2/freepats-general-midi.sf2) is 404, and the
# current FreePats General MIDI set is licensed GPLv3 (not CC0) and shipped as a
# .7z archive this fetch path cannot extract. Re-enable once a genuinely CC0
# source with a supported archive format (zip/tar[.gz|.bz2|.xz]) is identified.

# ── Sampled instruments: one at a time ────────────────────────────────────────
function(_vsco2_instrument name)
  yse_content_instrument(${ARGN}
    NAME    "${name}"
    URL     "https://raw.githubusercontent.com/sgossner/VSCO-2-CE/${_vsco2}"
    DEST    "sfz/vsco2"
    LICENSE "CC0-1.0")
endfunction()
function(_vcsl_instrument name)
  yse_content_instrument(${ARGN}
    NAME    "${name}"
    URL     "https://raw.githubusercontent.com/sgossner/VCSL/${_vcsl}"
    DEST    "sfz/vcsl"
    LICENSE "CC0-1.0")
endfunction()

_vsco2_instrument(vsco2-clarinet STARTER)
_vsco2_instrument(vsco2-piano STARTER)
_vsco2_instrument(vsco2-violins)
_vsco2_instrument(vsco2-violas)
_vsco2_instrument(vsco2-cellos)
_vsco2_instrument(vsco2-basses)
_vsco2_instrument(vsco2-flute)
_vsco2_instrument(vsco2-oboe)
_vsco2_instrument(vsco2-bassoon)
_vsco2_instrument(vsco2-horn)
_vsco2_instrument(vsco2-trumpet)
_vsco2_instrument(vsco2-trombone)
_vsco2_instrument(vsco2-tuba)
_vsco2_instrument(vsco2-harp)
_vcsl_instrument(vcsl-tenor-sax)
_vcsl_instrument(vcsl-folk-harp)
