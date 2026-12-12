# Shaders

The VPK carries the compiled programs (`.gxp`); their Cg sources are next to them. The build only packages
the `.gxp` files; it does not compile shaders.

## Common programs (`shaders/`)

Compiled with [open-shacccg](https://github.com/frangarcj/open-shacccg) (MIT; based on commit `26da8eb` with
local changes for these programs), not with Sony's shader compiler. The same files as in
[th06-vita-native](https://github.com/kan8223-dotcom/th06-vita-native).

| Program | Source SHA-256 | GXP SHA-256 | Use |
|---|---|---|---|
| draw_v.gxp | e23241c3…aaade | a866427a…918f5 | vertex program of the ordinary draws |
| draw_f.gxp | 5533d678…e7583 | 094cf5da…54363 | loaded at start-up (parameter lookup); not used for drawing |
| proven_uniform_f.gxp | c012b7e3…1035b | 4be80ff8…9fa77 | solid colour (uniform `uClearColor`) |
| proven_diffuse_f.gxp | 539a71bb…9f404 | 4c486928…c586e | interpolated vertex colour (TEXCOORD1) |
| proven_tint_f.gxp | b97240c8…26856 | 85fb0396…2c38a | texel × uniform `tint` |

## TH10 programs (`shaders/th10-fragment/`)

Compiled from the sources here with Sony's shader compiler (`libshacccg`), `-O2`, profile `sce_fp_psp2`
(`sce_vp_psp2` for the vertex program). The compiler is not part of this repository or the VPK. open-shacccg
does not yet produce equivalents of these programs that were verified on the device.

| Program | Source SHA-256 | GXP SHA-256 | Use |
|---|---|---|---|
| th10_diffuse_a1_f.gxp | 4a0df2b0…66c75 | 4359bacc…30faf | vertex colour, TH10 alpha test |
| th10_texture_a1_f.gxp | aee09be7…d3a97 | 080a6f06…33ec6 | texel × vertex colour, TH10 alpha test |
| th10_fog_a1_f.gxp | 581be164…11902 | 378e0963…020e6 | vertex colour, alpha test, per-pixel fog |
| th10_texfog_a1_f.gxp | d7687bcc…0bd72 | 39ac74fe…39c5b | texel × vertex colour, alpha test, per-pixel fog |
| th10_diffuse_blend_f.gxp | 90358ed3…4dc74 | eddabf2b…70dc9 | as `th10_diffuse_a1_f` without the discard |
| th10_texture_blend_f.gxp | 17299586…d5b41 | 330026e3…c70b7 | as `th10_texture_a1_f` without the discard |
| th10_fog_blend_f.gxp | 1d2926ce…f9a12 | 678a91cc…eec2a | as `th10_fog_a1_f` without the discard |
| th10_texfog_blend_f.gxp | 775ddb45…d368e | 59447d5b…aa034 | as `th10_texfog_a1_f` without the discard |
| th10_sprite_v.gxp | 4e73ebc4…16e0d | b3dba2fb…73942 | vertex program for the game's own 28-byte sprite vertices (viewport arithmetic on the GPU) |

The alpha-test programs discard a fragment when alpha × 255 is below 1 (the game's alpha reference). The
programs without the discard are used for blended draws that write no depth. Full hashes:
`sha256sum vita/shared-snapshot/touhou-modern-vita/shaders/* vita/shared-snapshot/touhou-modern-vita/shaders/th10-fragment/*`.
