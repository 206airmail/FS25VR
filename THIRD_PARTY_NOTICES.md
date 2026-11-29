# Third-party notices

## OpenXR loader (`openxr_loader.dll`, redistributed in releases)

Copyright (c) 2017-2025 The Khronos Group Inc. and contributors.
Licensed under the Apache License, Version 2.0. The full license text ships as
`LICENSE-openxr-loader.txt` in release packages and is available at
https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/main/LICENSE.

The OpenXR headers used to build the bridge come from the same SDK under the same license.

## cgltf (`src/third_party/cgltf.h`, compiled into the bridge)

cgltf 1.15 (https://github.com/jkuhlmann/cgltf), a glTF 2.0 parser, reads the controller models
the OpenXR runtime provides. Copyright (c) 2018-2021 Johannes Kuhlmann. MIT License:

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
associated documentation files (the "Software"), to deal in the Software without restriction,
including without limitation the rights to use, copy, modify, merge, publish, distribute,
sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or
substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

cgltf embeds jsmn (https://github.com/zserge/jsmn), a JSON tokenizer, Copyright (c) 2010 Serge A.
Zaitsev, under the same MIT License terms as above.

## Luau

The Luau command-line compiler (https://github.com/luau-lang/luau, MIT License) is used during
development to syntax-check the Lua mod. It is not redistributed.

## Not included

This project contains no code, assets or files from Farming Simulator 25 or the GIANTS Engine.
It does not modify game files on disk.
