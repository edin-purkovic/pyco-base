# thirdparty

Vendored on purpose: SDL3, SDL3_mixer, stb, the fonts, the Tabler icons and the Kenney art, each with its licence
beside it. `THIRD-PARTY-NOTICES.txt` at the root carries the notices of what a build compiles in.

## What is removed from the upstream releases

pyco base keeps only permissively licensed material in its tree, so these files of the upstream releases are removed.
None of them is built: `thirdparty/CMakeLists.txt` turns SDL_mixer's MIDI, SDL's tests and examples and SDL_mixer's
examples off, and nothing reads the Visual Studio projects. A version bump removes them again.

| release | removed | licence | what read it |
| --- | --- | --- | --- |
| `SDL3-3.4.20` | `test/sample.wav` | a song excerpt distributed with SDL by its author's permission, not an open licence | SDL's tests and examples |
| `SDL3-3.4.20` | `test/sword.wav` | CC-BY 4.0 | SDL's examples |
| `SDL3_mixer-3.2.4` | `src/timidity/` | Perl Artistic License 1.0 | the MIDI decoder (`SDLMIXER_MIDI_TIMIDITY`) |
| `SDL3_mixer-3.2.4` | `VisualC/external/` | prebuilt DLLs and their headers: libgme (LGPL-2.1), libogg, libopus, libopusfile, libwavpack, libxmp | the Visual Studio project's optional decoders |

The upstream files that name them are left as released: SDL's `test/LICENSE.txt`, its example list
(`examples/CMakeLists.txt`), and both libraries' Visual Studio and Xcode projects. Turning SDL_mixer's MIDI or SDL's
examples on needs the removed files back.
