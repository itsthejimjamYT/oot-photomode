// Lens effects: bloom and chromatic aberration (lens-effects session, 2026-11-26). The film shader's "LENS EFFECTS"
// block (core/shaders/film.glsl) reads this pack from the grade LUT's effects row (row 36), texels 96..109.
// Vulkan only; the D3D / OpenGL film passes do not draw these effects.
//
// Every scale here is an ESTIMATE, a look choice (no lens measured): bloom radius 1..9 % of the frame's longer side,
// bloom amount up to 0.8 of the bright light, chromatic aberration up to 0.35 % of the width at the frame's corners.
#include "Photomode.h"

#include <algorithm>

namespace pm
{
	bool Photomode::LensFxActive() const
	{
		return _cameraOn && ((_bloomOn && _bloomStrength > 0) || (_caOn && _caStrength > 0));
	}

	std::array<float, 14> Photomode::LensPack() const
	{
		std::array<float, 14> p{};
		// (a tiled photo always gets the tile -> whole photo transform: the vignette reads it too, so it sits once in the
		// photo's corners and not in every tile's: the user 2026-11-29 "tiling looking bad ... the vignette applying to each tile")
		if (!LensFxActive() && !TiledActive()) return p;
		if (LensFxActive() && _bloomOn && _bloomStrength > 0) {
			p[0] = std::clamp(_bloomStrength, 0, 100) / 100.0F * 0.8F;               // ESTIMATE
			p[1] = 0.01F + std::clamp(_bloomSize, 0, 100) / 100.0F * 0.08F;         // ESTIMATE
			p[2] = std::max(0.05F, std::clamp(_bloomThreshold, 0, 100) / 100.0F);  // exposed linear light (1 = white)
		}
		if (LensFxActive() && _caOn && _caStrength > 0) p[3] = std::clamp(_caStrength, 0, 100) / 100.0F * 0.0035F;  // ESTIMATE
		// this pass's uv -> the whole photo's uv (a tile of a tiled photo, or the sideways render of a vertical photo)
		const auto proj = MaskProjection();
		for (std::size_t i = 0; i < proj.size(); ++i) p[4 + i] = proj[i];
		double tileScale = 1.0;
		if (TiledActive()) tileScale = _tiled.pan && _tiled.tileTanX > 1e-6 ? _tiled.tanX / _tiled.tileTanX : static_cast<double>(_tiled.n);
		p[13] = static_cast<float>(std::max(tileScale, 1.0));
		return p;
	}
}
