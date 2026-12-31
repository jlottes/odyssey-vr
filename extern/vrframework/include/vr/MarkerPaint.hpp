#pragma once
#include <cstdint>

// The object markers at the distance of whatever they cover (30 Dec).
//
// The game draws its markers (over loot, people, objectives) into a picture of their own, which is
// laid over the finished scene. It hangs each of them about 3 m from ITS camera, on the line to what
// it marks. That camera does not know where the player's head is, so for a head half a metre away a
// marker stood 10 degrees beside its target (30 Dec). So the markers are drawn as that camera
// sees them (SceneTwin.cpp, marker_pass): each then lies exactly in the direction of its target. Here
// it gets a distance, and from the two its place in each eye's picture.
//
// The distance is, in this order: that of what it marks, if the game has told (Mark, below); that of a person the game shows an outline of through walls, just
// below the marker (the game has a depth picture of only those); that of a person in plain view there
// (the scene's stencil marks living things); that of whatever the marker covers, a wall included.
//
// The game's own calls cannot be moved one by one: it draws several markers with one call, and
// what tells them apart is only in tables on the graphics card. So the finished picture is taken
// apart instead, in blocks of 16 x 16 pixels: blocks with something in them that touch are one
// marker (its icon, its frame, the text under it) and move as one piece. A marker glides to a new
// distance over a few frames instead of jumping. Something larger than a third of the picture is no
// marker and stays where it is.
//
// Compute steps only, on the context given (which may be recording a list); what they change of
// its settings is put back.
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace markerpaint {
    // Places are in the view's axes (x right, y up, z back), in the game's metres.
    struct Eyes {
        float lens_x{ 0.0f }, lens_y{ 0.0f }; // the projection's [0][0] and [1][1]
        float mid_x{ 0.0f }, mid_y{ 0.0f };   // where straight ahead is in the picture: -1 left or bottom, 0 the middle, 1 right or top
        float near_plane{ 0.0f };             // depth value = near_plane / metres
        float drawn_from[3]{};                // from the game's eye to the place the markers were drawn from
        float other[3]{};                     // from the game's eye to the other eye
    };
    // A marker the game has told about: where in the picture its anchor is drawn (pixels, from the top
    // left), and how far away from there each eye sees what it marks; and that thing's depth value.
    struct Mark {
        float at[2]{};
        float here[2]{};
        float there[2]{};
        float depth{ 0.0f };
        float unused{ 0.0f };
    };
    constexpr unsigned k_max_marks = 64;
    struct Pictures {
        ID3D11ShaderResourceView* here{ nullptr };  // for the game's eye
        ID3D11ShaderResourceView* there{ nullptr }; // for the other eye
    };
    // `markers`: the markers' picture, w x h, premultiplied. `depth`: the scene's depth as the game's
    // eye sees it (0 = endlessly far), any size, same view. `outlined`: the depth picture of the
    // people shown through walls, the same size as `depth`, or nullptr. Returns the pictures for the
    // two eyes (kept here, made again by the next call), or nothing.
    Pictures run(ID3D11DeviceContext* context, ID3D11ShaderResourceView* markers, unsigned w, unsigned h, ID3D11Texture2D* depth, ID3D11Texture2D* outlined, const Eyes& eyes,
                 const Mark* marks = nullptr, unsigned mark_count = 0);
    // Why the last call that failed did (a constant string).
    const char* trouble();
    // For the log and the test: the numbers of an earlier run, read back without waiting. `found`
    // markers, how many were too large, how many got the distance of what the game says they mark, of a
    // person (outlined, in plain view), and
    // the least and most pixels between a marker's places in the two eyes.
    struct Report {
        bool have{ false };
        uint32_t found{ 0 };
        uint32_t too_large{ 0 };
        uint32_t told{ 0 }, outlined{ 0 }, people{ 0 };
        float least{ 0.0f }, most{ 0.0f };
    };
    // On the immediate context, once a frame at most.
    Report report(ID3D11DeviceContext* immediate);
}
