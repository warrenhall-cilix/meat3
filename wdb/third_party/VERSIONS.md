# Vendored third-party trees

Plain copies (not submodules). Update both together to the same release tag.

| Component | Tag | Commit SHA | Upstream |
|---|---|---|---|
| Vulkan-Headers | v1.4.365 | c46850864f4661461b0f6cb9922c058ffea4915e | https://github.com/KhronosGroup/Vulkan-Headers |
| Vulkan-Utility-Libraries | v1.4.365 | 68b0ae52a6cc8de7df3af7b549e9a2efa7c78d8a | https://github.com/KhronosGroup/Vulkan-Utility-Libraries |
| doctest | v2.4.11 | not recorded (fetched as raw file; doctest.h sha1 9371b68a3d2cc4e98f488594c9fc63899ef09c15) | https://github.com/doctest/doctest |
| font8x8 | none (master) | 8e279d2d864e79128e96188a6b9526cfa3fbfef9 (font8x8_basic.h sha256 49d8df366296b203ca3211bc0672cf2a762135bf12710735b6292756b19dffd5) | https://github.com/dhepper/font8x8 |

Note: the Vulkan-Headers v1.4.365 tag is annotated (tag object b2ff582b...); the SHA above is the dereferenced commit.

Parts kept:
- Vulkan-Headers: `include/` (vulkan, vk_video), `registry/` (vk.xml, video.xml, generator python), licences.
- Vulkan-Utility-Libraries: `include/vulkan/` (utility/, layer/ settings, vk_enum_string_helper.h), `src/` (safe-struct sources), `scripts/` (generators), licences.

Note: `vk_layer_dispatch_table.h` no longer exists upstream; the layer dispatch tables are
`vulkan/utility/vk_dispatch_table.h` (VkuInstanceDispatchTable / VkuDeviceDispatchTable).
Loader-layer interface structs (VkLayerInstanceCreateInfo etc.) come from Vulkan-Headers `vulkan/vk_layer.h`.

Parts kept (doctest): `doctest/doctest.h` (single header, MIT) and `LICENSE.txt`. Used by tests/unit only.

Parts kept (font8x8): `font8x8/font8x8_basic.h` only (public domain). `src/layer/hud/shaders/build_hud.sh` turns it into
`hud_font.glsl` (slot 0x7F redrawn as an em dash) for the HUD fragment shader.
