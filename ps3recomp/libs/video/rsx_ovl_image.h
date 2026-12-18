/* Image overlay for the D3D12 backend (ps3_overlay_image on UWP / Xbox).
 * Included by rsx_d3d12_backend.c AFTER <d3d12.h>. Windows-only, like rsx_hud.c.
 *
 * ps3_overlay_image(rgba, w, h, cx, bottom, height) (defined in rsx_ovl_image.c
 * under PS3RECOMP_UWP) hands over a premultiplied RGBA8 picture from any thread.
 * rsx_ovl_image_pass draws it alpha-blended into the frame's render target,
 * centred at cx * width, its bottom edge at bottom * height, height * height tall
 * (aspect kept). rgba NULL hides it. Does nothing until a picture is posted. */
#ifndef RSX_OVL_IMAGE_H
#define RSX_OVL_IMAGE_H

#ifdef _WIN32

#include <d3d12.h>

void rsx_ovl_image_pass(ID3D12Device* dev, ID3D12CommandQueue* q,
                        ID3D12GraphicsCommandList* cl,
                        D3D12_CPU_DESCRIPTOR_HANDLE rtv, unsigned w, unsigned h);

#endif /* _WIN32 */

#endif /* RSX_OVL_IMAGE_H */
