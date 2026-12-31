#pragma once

// Small post-processing step applied to each eye image on its way to the headset.
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace postfx {
    // Draw `source` into `dest` through a single-frame edge-smoothing filter (FXAA-style: it
    // looks only at the current image, so alternating eyes cannot confuse it).
    // Returns false if it could not be done; the caller should then copy the image as usual.
    bool fxaa(ID3D11DeviceContext* context, ID3D11Texture2D* source, ID3D11Texture2D* dest);

    // Forget cached views (call when the textures involved are being destroyed).
    void reset();
}
