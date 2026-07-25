# Third-Party Notices

PCM Player itself is licensed under the Apache License 2.0 (see `LICENSE`).
It bundles the following third-party components, each under its own license.
None of these licenses impose copyleft obligations on PCM Player.

| Component | File(s) | Upstream | License |
|-----------|---------|----------|---------|
| minimp3   | `minimp3.h` | https://github.com/lieff/minimp3 | CC0 1.0 (public domain) |
| miniz     | `miniz.c`, `miniz.h` | https://github.com/richgel999/miniz | MIT |

The BTRON application headers (`basic.h`, `tcode.h`, `hmi.h`, ...) and the
brightv/超漢字 (B-right/V) build toolchain and libraries referenced by
`build-pcmplay.sh` are **not** part of this repository and are **not**
redistributed here. They are proprietary components of the 超漢字 / B-right/V
SDK and must be obtained separately.

---

## minimp3 (minimp3.h)

    https://github.com/lieff/minimp3
    To the extent possible under law, the author(s) have dedicated all copyright
    and related and neighboring rights to this software to the public domain
    worldwide. This software is distributed without any warranty.
    See <http://creativecommons.org/publicdomain/zero/1.0/>.

---

## miniz (miniz.c, miniz.h)

Full text is also provided verbatim in `miniz_LICENSE`.

    Copyright 2013-2014 RAD Game Tools and Valve Software
    Copyright 2010-2014 Rich Geldreich and Tenacious Software LLC

    All Rights Reserved.

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
    THE SOFTWARE.

---

## Not included: AAC decoder

An experimental in-house AAC-LC decoder lives in a separate `aac/` directory
that is intentionally **excluded** from this repository (see `.gitignore`) for
licensing reasons and is **not** part of the built player. PCM Player as
published decodes WAV and MP3 (via minimp3) only.
