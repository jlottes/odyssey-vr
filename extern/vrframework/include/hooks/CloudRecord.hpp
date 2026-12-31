#pragma once
#include <d3d11.h>

// Study aid (29 Dec 2026: "clouds at the edge of the image can be initially black (unlit),
// until i look at them"). The game keeps the clouds and their light in tables laid over the sky
// around the player, and works out afresh only the pieces ("tiles") that a compute step
// ("CloudsCullCacheTiles") finds in view. With every save of both eyes' pictures this keeps, for
// about two frames, what each of the clouds' compute steps is given:
//   vr_capture\clouds_<n>.txt   the steps in order: shader, size of the call, what it reads and writes
//   vr_capture\clouds_<n>.bin   the contents: records of uint32 number, uint32 bytes, the bytes
// Read by tools\analysis\cloud_tiles.py.
namespace cloudrecord {
    // Any thread: keep the frames of the next `presents` presents (this one included) as record `number`.
    void request(int number, int presents = 3);
    bool active();
    // Around the game's own compute call (`args` and `offset` where the card reads the size itself).
    void before(ID3D11DeviceContext* context, unsigned x, unsigned y, unsigned z, ID3D11Buffer* args, unsigned offset);
    void after(ID3D11DeviceContext* context);
    // At every present, with the immediate context.
    void on_present(ID3D11DeviceContext* context);
}
