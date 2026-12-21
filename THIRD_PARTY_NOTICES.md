# Third-Party Licenses & Notices

This file accompanies both the source repository and all open-source binary
release artifacts (`releases/efi/` and `releases/companion/`) for the OPPO Pad
Mini (`OPD2515`) Native macOS Port.

We gratefully acknowledge the **[UniXNU](https://github.com/UniXNU/UniXNU)**
project and all upstream open-source contributors whose work makes this port
possible.

---

## 1. BSD-2-Clause-Patent Components

The following upstream components and derived works are licensed under
**`BSD-2-Clause-Patent`**:

- **UniXNU**, **UniXNU-sheng**, **RamBlock**, **XnuPrelink**
  (`https://github.com/UniXNU/UniXNU`, `https://github.com/UniXNU/UniXNU-sheng`)
  - `Copyright (c) 2026, UniXNU contributors. All rights reserved.`
  - Used in: `releases/efi/UniXNU.efi`, `board/opd2515/package/qcom/*`,
    `board/opd2515/package/qcom_iris/kernel/{VtHost.cpp,VtParavirt.cpp,VtWire.h}`,
    build/prelink pipeline, and board helpers.
- **DarwinBoot** (`https://github.com/UniXNU/DarwinBoot`)
  - `Copyright (c) 2026, DarwinBoot contributors. All rights reserved.`
  - Used in: `releases/efi/DarwinBoot.efi`.
- **ArmCpu** (`https://github.com/UniXNU/ArmCpu`)
  - `Copyright (c) 2026, ArmCpu contributors. All rights reserved.`
- **ArmVirtPlatform**, **ArmDTPlatform**, **GopFramebuffer**, **SoftwareAES**, **AdrenoFirmware**
  (`https://github.com/UniXNU/`)
  - `Copyright (c) 2026, ArmVirtPlatform contributors. All rights reserved.`
- **QcomGeniSpi** (`https://github.com/UniXNU/QcomGeniSpi`)
  - `Copyright (c) 2026, NativeGeniSpi contributors. All rights reserved.`
- **AppleKeyStoreState** (`https://github.com/UniXNU/AppleKeyStoreState`)
  - `Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.`
  - Portions adapted in: `board/opd2515/package/Opd2515KeyStoreState.h`.
- **VerifiedRoot** (`https://github.com/UniXNU/VerifiedRoot`)
  - `Copyright (c) 2026, VerifiedRoot contributors. All rights reserved.`
- **UniXNU-iceland** (`https://github.com/mzakamin-hub/UniXNU-iceland`)
  - `Copyright (c) 2026, UniXNU-iceland contributors. All rights reserved.`
  - Portions adapted in: `board/opd2515/package/{Opd2515AgxAccelerator.cpp,Opd2515AudioDevice.cpp,Opd2515AudioVolume.h,OriginalUsbXhciABI.h}`.
- **TianoCore EDK2** (`https://github.com/tianocore/edk2`)
  - `Copyright (c) 2019, TianoCore and contributors. All rights reserved.`
  - Used to build `releases/efi/UniXNU.efi` and `releases/efi/DarwinBoot.efi`.

### Full Text of BSD-2-Clause-Patent

```text
SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

---

## 2. MIT Licensed Components

The following upstream components used or derived from by this project are
licensed under the **MIT License**:

- **AdrenoMetal** (`https://github.com/UniXNU/AdrenoMetal`, fork `https://github.com/GuangYiDing/AdrenoMetal`)
  - `Copyright (c) 2026 NativeMetal contributors`
- **Adreno740** (`https://github.com/UniXNU/Adreno740`)
  - `Copyright (c) 2026 NativeAdreno contributors`
- **ArmSmmu4K** (`https://github.com/UniXNU/ArmSmmu4K`, fork `https://github.com/GuangYiDing/ArmSmmu4K`)
  - `Copyright (c) 2026 ArmSmmu4K contributors`
- **AdrenoPM4** (`https://github.com/UniXNU/AdrenoPM4`)
  - `Copyright (c) 2026 AdrenoPM4 contributors`
- **AirNir** (`https://github.com/UniXNU/AirNir`)
  - `Copyright (c) 2026 AirNir contributors`

### Full Text of MIT License

```text
MIT License

Copyright (c) 2026 NativeMetal contributors
Copyright (c) 2026 NativeAdreno contributors
Copyright (c) 2026 ArmSmmu4K contributors
Copyright (c) 2026 AdrenoPM4 contributors
Copyright (c) 2026 AirNir contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## 3. BSD-2-Clause Components

### 3.1 UniXNURamDiskDxe (bundled inside `releases/efi/UniXNU.efi`)

```text
Copyright (c) Andrei Warkentin. All rights reserved.
Copyright (c) Apple Inc. All rights reserved.
Copyright (c) ARM Limited. All rights reserved.
Copyright (c) Bingxing Wang. All rights reserved.
Copyright (c) DuoWoA authors. All rights reserved.
Copyright (c) Intel Corporation. All rights reserved.
Copyright (c) Linaro Limited. All rights reserved.
Copyright (c) Microsoft Corporation. All rights reserved.
Copyright (c) Samuel Tulach. All rights reserved.
Copyright (c) The Android Open Source Project. All rights reserved.
Copyright (c) The Linux Foundation. All rights reserved.
Copyright (c) Travis Geiselbrecht. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

* Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.
* Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in
  the documentation and/or other materials provided with the
  distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

### 3.2 ShengUfs & QcomBaseband

- **ShengUfs** (`https://github.com/UniXNU/ShengUfs`)
  - `Copyright (c) 2026, blu-sharky`
- **QcomBaseband** (`https://github.com/UniXNU/QcomBaseband`)
  - `Copyright (c) 2026, Trogdor-ipadOS contributors`

```text
BSD 2-Clause License

Copyright (c) 2026, blu-sharky
Copyright (c) 2026, Trogdor-ipadOS contributors
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

---

## 4. GPL-2.0-only Component (`board/opd2515/package/qcom_iris/`)

The 25 files marked `SPDX-License-Identifier: GPL-2.0-only` under
`board/opd2515/package/qcom_iris/` are derived from `UniXNU/QcomIris` and the
Linux kernel Qualcomm Iris video driver (`drivers/media/platform/qcom/iris`):

- `Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.`
- `Copyright (c) 2026, UniXNU contributors.`
- Full license text: [`LICENSES/GPL-2.0-only.txt`](LICENSES/GPL-2.0-only.txt)
  and [`board/opd2515/package/qcom_iris/LICENSE`](board/opd2515/package/qcom_iris/LICENSE).

**Compliance boundary**: These files are distributed **in source form only**.
Because `GPL-2.0-only` is incompatible with `APSL-2.0` (XNU) and proprietary
Apple `kernelcache` kexts when linked into a single distributed binary, this
repository does **not** distribute prebuilt kernel images (`kernel.macho` /
`boot.img` / `.opdpkg`). Users who compile a kernel image locally for personal
use on their own device must **not** publicly redistribute the resulting
combined kernel binary.

---

## 5. Additional Build-Time Upstream Dependencies (Not Redistributed Here)

The following external projects are fetched locally only when a user builds from
source (`docs/BUILD_FROM_SOURCE.md`) or builds optional companion tools:

- **Apple Open Source** (`xnu`, `IOStorageFamily`, `IOHIDFamily`, `AvailabilityVersions`) —
  Apple Public Source License 2.0 (`APSL-2.0`, full text in [`LICENSES/APSL-2.0.txt`](LICENSES/APSL-2.0.txt)).
- **Apple Open Source** (`libdispatch`, `libplatform`, `libpthread`) — Apache-2.0 / APSL-2.0.
- **Apple `corecrypto`** — Apple CoreCrypto Internal Use License Agreement (non-redistributable; fetched locally only for personal verification/build).
- **metal2vulkan** (inside `AdrenoMetal`) — dual-licensed `GPL-2.0-or-later OR LGPL-3.0-or-later`.
- **Mesa / Freedreno Turnip** (inside `AdrenoMetal` builds) — `MIT`.
- **gbl_root_canoe** (`https://github.com/SuperTurtleDev/gbl_root_canoe`, fork `https://github.com/GuangYiDing/gbl_root_canoe`) — `GPL-3.0-only` (full text in [`LICENSES/GPL-3.0-only.txt`](LICENSES/GPL-3.0-only.txt)).
- **librime** (`BSD-3-Clause`) & **rime-ice** (`GPL-3.0-only`) — used only when a user locally builds the optional `tools/tablet/OPDInputMethod/` Chinese IME.
