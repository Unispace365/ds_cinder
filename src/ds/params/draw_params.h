#pragma once

#include <cinder/Rect.h>

namespace ds {

/**
 * \class DrawParams
 * \brief Provided to sprites for draw()ing functions.
 */
class DrawParams {
  public:
	DrawParams() {};
	float mParentOpacity = 1.0f;

	// if this exists, this sprite will be used as the position basis for calculating clipping planes
	// this is primarily for situations where you're drawing clipped sprites into an FBO or texture
	ds::ui::Sprite* mClippingParent = nullptr;

	// Use the transform supplied to drawClient() as the source of truth for clipping and other screen-space
	// rendering. This is intended for drawing an existing sprite tree at a second location.
	bool mAlternativeRender = false;

	// Effective screen-space clip established within an alternative-rendered subtree. It deliberately excludes
	// clipping ancestors outside that subtree, whose transforms belong to the sprite's normal scene location.
	bool	  mHasAlternativeClipBounds = false;
	ci::Rectf mAlternativeClipBounds;
};

} // namespace ds
