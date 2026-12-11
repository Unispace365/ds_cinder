#include "stdafx.h"

#ifdef _WIN32
// Put a manifest dependency to the gtk/ directory so we can keep GStreamer dlls in their own directory
#pragma comment(linker, "/manifestdependency:\"name='gstreamer' version='1.0.0.0' type='win32'\"")
#endif


#include "gst_video.h"

#include <ds/app/app.h>
#include <ds/app/blob_reader.h>
#include <ds/app/blob_registry.h>
#include <ds/app/engine/engine.h>
#include <ds/app/engine/engine_io_defs.h>
#include <ds/app/environment.h>
#include <ds/data/data_buffer.h>
#include <ds/data/resource_list.h>
#include <ds/debug/computer_info.h>
#include <ds/debug/logger.h>
#include <ds/ui/sprite/sprite_engine.h>
#include <ds/util/float_util.h>

#include "gstreamer/gstreamer_wrapper.h"
#include "gstreamer/video_meta_cache.h"
#include "private/gst_video_service.h"

#include <cinder/gl/Fbo.h>

#include <gst/net/gstnettimeprovider.h>

#include <mutex>

#include <ds/network/network_info.h>

// #include "network_info.h"

using namespace ci;
using namespace gstwrapper;

namespace ds::ui {

namespace {
	ds::ui::VideoMetaCache CACHE("gstreamer-3");
	const ds::BitMask	   GSTREAMER_LOG = ds::Logger::newModule("gstreamer");
	template <typename T>
	void noop(T){/* no op */};
	auto void_noop = []() -> void { /* no op */ };

	static std::string yuv_vert = "#version 150\n"
								  "uniform mat4       ciModelMatrix;\n"
								  "uniform mat4       ciModelViewProjection;\n"
								  "uniform vec4       uClipPlane0;\n"
								  "uniform vec4       uClipPlane1;\n"
								  "uniform vec4       uClipPlane2;\n"
								  "uniform vec4       uClipPlane3;\n"
								  "in vec4            ciPosition;\n"
								  "in vec2            ciTexCoord0;\n"
								  "in vec4            ciColor;\n"
								  "out vec2           TexCoord0;\n"
								  "out vec4           Color;\n"
								  "void main()\n"
								  "{\n"
								  "    gl_Position = ciModelViewProjection * ciPosition;\n"
								  "    TexCoord0 = ciTexCoord0;\n"
								  "    Color = ciColor;\n"
								  "    gl_ClipDistance[0] = dot(ciModelMatrix * ciPosition, uClipPlane0);\n"
								  "    gl_ClipDistance[1] = dot(ciModelMatrix * ciPosition, uClipPlane1);\n"
								  "    gl_ClipDistance[2] = dot(ciModelMatrix * ciPosition, uClipPlane2);\n"
								  "    gl_ClipDistance[3] = dot(ciModelMatrix * ciPosition, uClipPlane3);\n"
								  "}\n";

	const static std::string yuv_frag = "#version 150\n"
										"uniform sampler2D gsuTexture0;"
										"uniform sampler2D gsuTexture1;"
										"uniform sampler2D gsuTexture2;"
										"in vec2            TexCoord0;\n"
										"in vec4            Color;\n"
										"out vec4           oColor;\n"
										"void main(){"
										"float y = texture2D(gsuTexture0, TexCoord0).r;"
										"float u = texture2D(gsuTexture1, TexCoord0).r;"
										"float v = texture2D(gsuTexture2, TexCoord0).r;"
										"u = u - 0.5;"
										"v = v - 0.5;"
										"oColor = Color * vec4( (y + (1.403 * v)) * 1.1643835 - 0.062745, (y - (0.344 "
										"* u) - (0.714 * v)) * 1.1643835 - 0.062745, (y "
										"+ (1.770 * u)) * 1.1643835 - 0.062745, Color.a);\n"
										"}";

	class Init {
	  public:
		Init() {
			ds::App::AddStartup("GstVideo", [](ds::Engine& e) {
				ds::gstreamer::GstVideoService* w = new ds::gstreamer::GstVideoService(e);
				if (w) {
					e.addService("gst_video", *w);
				}

				e.installSprite([](ds::BlobRegistry& r) { ds::ui::GstVideo::installAsServer(r); },
								[](ds::BlobRegistry& r) { ds::ui::GstVideo::installAsClient(r); });
			});
		}
		void doNothing() {}
	};

	Init INIT;

	char BLOB_TYPE = 0;

	const char mMuteAtt		 = 81;
	const char mStatusAtt	 = 82;
	const char mVolumeAtt	 = 83;
	const char mLoopingAtt	 = 84;
	const char mAutoStartAtt = 85;
	const char mPathAtt		 = 86;
	const char mPosAtt		 = 87;
	const char mSyncAtt		 = 88;
	const char mPanAtt		 = 89;

	// Fuck you, 90

	const char mFastPosAtt		  = 91;
	const char mUpdateAtt		  = 92;
	const char mUpdateBaseTimeAtt = 93;
	const char mUpdateSeekTimeAtt = 94;
	const char mSeekAtt			  = 95;
	const char mInstancesAtt	  = 96;
	const char mDoSyncAtt		  = 97;
	const char mClientCompleteAtt = 98;

	const DirtyState& mPosDirty = newUniqueDirtyState();

	const DirtyState& mPathDirty = newUniqueDirtyState();

	const DirtyState& mMuteDirty   = newUniqueDirtyState();
	const DirtyState& mStatusDirty = newUniqueDirtyState();
	const DirtyState& mUpdateDirty = newUniqueDirtyState();

	const DirtyState& mVolumeDirty	  = newUniqueDirtyState();
	const DirtyState& mPanDirty		  = newUniqueDirtyState();
	const DirtyState& mLoopingDirty	  = newUniqueDirtyState();
	const DirtyState& mAutoStartDirty = newUniqueDirtyState();
	const DirtyState& mSyncDirty	  = newUniqueDirtyState();

	const DirtyState& mFastPosDirty	 = newUniqueDirtyState();
	const DirtyState& mBaseTimeDirty = newUniqueDirtyState();
	const DirtyState& mSeekTimeDirty = newUniqueDirtyState();
	const DirtyState& mSeekDirty	 = newUniqueDirtyState();

	const DirtyState& mInstancesDirty = newUniqueDirtyState();
	const DirtyState& mDoSyncDirty	  = newUniqueDirtyState();

	static int NUM_VIDEOS = 0;
} // namespace

std::unordered_map<std::string,GstVideo*> GstVideo::mPrimaryStreams = std::unordered_map<std::string, GstVideo*>();

GstVideo& GstVideo::makeVideo(SpriteEngine& e, Sprite* parent) {
	return makeAlloc<ds::ui::GstVideo>([&e]() -> ds::ui::GstVideo* { return new ds::ui::GstVideo(e); }, parent);
}

void GstVideo::installAsServer(ds::BlobRegistry& registry) {
	BLOB_TYPE = registry.add([](BlobReader& r) { Sprite::handleBlobFromClient(r); });
}

void GstVideo::installAsClient(ds::BlobRegistry& registry) {
	BLOB_TYPE = registry.add([](BlobReader& r) { Sprite::handleBlobFromServer<GstVideo>(r); });
}

std::unordered_map<std::string, ci::vec2> GstVideo::mDeviceResolutionMap;

/**
 * Video
 */
GstVideo::GstVideo(SpriteEngine& engine)
  : Sprite(engine)
  , mGstreamerWrapper(new gstwrapper::GStreamerWrapper())
  , mColorType(kColorTypeTransparent)
  , mVideoSize(0, 0)
  , mCachedDuration(0)
  , mFilename("")
  , mStatus(Status::STATUS_STOPPED)
  , mPlaySingleFrameFunction(nullptr)
  , mVideoCompleteFn(void_noop)
  , mStatusFn(noop<const Status&>)
  , mErrorFn(nullptr)
  , mPan(0.0f)
  , mLooping(false)
  , mMuted(false)
  , mOutOfBoundsMuted(true)
  , mAllowOutOfBoundsMuted(true)
  , mEngineMuted(false)
  , mAutoStart(false)
  , mShouldPlay(false)
  , mShouldSync(false)
  , mStreaming(false)
  , mDrawable(false)
  , mAutoExtendIdle(false)
  , mPlaySingleFrame(false)
  , mSingleFrameStop(true)
  , mStatusChanged(true)
  , mGenerateAudioBuffer(false)
  , mServerOnlyMode(false)
  , mServerPlayStatus(Status::STATUS_STOPPED)
  , mServerDuration(0)
  , mServerPosition(0)
  , mClientVideoCompleted(false)
  , mStreamingLatency(200000000)
  , mBaseTime(0)
  , mSeekTime(0)
  , mNetPort(-1)
  , mDoSyncronization(true) {
	mLayoutFixedAspect = true;
	mBlobType		   = BLOB_TYPE;

	mEngineMuted = mEngine.getMute();

	// Prevent a race condition that could set the net clock before we get all the attributes.
	if (mEngine.getMode() == ds::ui::SpriteEngine::CLIENT_MODE) {
		mDoSyncronization = false;
	}

	setTransparent(false);
	setUseShaderTexture(true);

	NUM_VIDEOS++;
	DS_LOG_VERBOSE(4, "Adding a video, number: " << NUM_VIDEOS);
	
}

GstVideo::~GstVideo() {
	unregisterPrimaryStream();
	NUM_VIDEOS--;
	DS_LOG_VERBOSE(4, "Removing a video, number: " << NUM_VIDEOS);
}

void GstVideo::unregisterPrimaryStream() {
	const auto it = mPrimaryStreams.find(mFilename);
	if (it != mPrimaryStreams.end() && it->second == this) {
		DS_LOG_INFO("[Stream] Primary released sprite=" << this << " wrapper=" << mGstreamerWrapper.get());
		mPrimaryStreams.erase(it);
	}
	mIsPrimaryStream = true;
}

void GstVideo::generateAudioBuffer(bool enableAudioBuffer) {
	mGenerateAudioBuffer = enableAudioBuffer;
}

void GstVideo::wantAudioBuffer(bool doWantAudioBuffer) {
	if (mGstreamerWrapper) {
		mGstreamerWrapper->setAudioBufferWanted(doWantAudioBuffer);
	}
}

float GstVideo::getVideoPlayingFramerate() {
	if (mBufferUpdateTimes.size() < 2) return 0.0f;
	float deltaTime = (float)(mBufferUpdateTimes.back() - mBufferUpdateTimes.front()) / 1000000.0f;
	return (float)(mBufferUpdateTimes.size() - 1) / deltaTime;
}

void GstVideo::setAutoSynchronize(const bool doSync) {
	mDoSyncronization = doSync;
	markAsDirty(mDoSyncDirty);
}

void GstVideo::setPlayableInstances(const std::vector<std::string>& instanceNames) {
	mPlayableInstances = instanceNames;
	markAsDirty(mInstancesDirty);
}

unsigned char* GstVideo::getRawVideoData() {
	return mGstreamerWrapper->getVideo();
}

size_t GstVideo::getRawVideoDataSize() {
	return mGstreamerWrapper->getVideoBufferSize();
}

unsigned char* GstVideo::getRawAudioData() {
	return mGstreamerWrapper->getAudio();
}

size_t GstVideo::getRawAudioDataSize() {
	return mGstreamerWrapper->getAudioBufferSize();
}

void* GstVideo::getGstreamerElementByName(const std::string& theName) {
	return mGstreamerWrapper->getElementByName(theName);
}

void GstVideo::onUpdateServer(const UpdateParams& up) {

	mGstreamerWrapper->update();

	if (mGstreamerWrapper->isNewLoop()) {
		DS_LOG_VERBOSE(4, "GstVideo: video starting new loop");

		mGstreamerWrapper->clearNewLoop();
		markAsDirty(mBaseTimeDirty);
		markAsDirty(mSeekDirty);
	} else if (mGstreamerWrapper->isPlayFromPause()) {

		// m_StartTime is used for pause/resume operations
		mGstreamerWrapper->clearPlayFromPause();
		mBaseTime = mGstreamerWrapper->getBaseTime();
		mSeekTime = mGstreamerWrapper->getSeekTime();

		markAsDirty(mBaseTimeDirty);
		markAsDirty(mSeekTimeDirty);

		// check wrapper for new time sync.  If new, mark as dirty
		// Don't try to sync base-time while fast seeking
	} else if (mGstreamerWrapper->getBaseTime() != mBaseTime) {
		mBaseTime = mGstreamerWrapper->getBaseTime();
		markAsDirty(mBaseTimeDirty);
	}

	checkStatus();
	checkOutOfBounds();

	if (mAutoExtendIdle && mStatus == Status::STATUS_PLAYING) {
		DS_LOG_VERBOSE(5, "GstVideo: Extending idle timeout");

		mEngine.resetIdleTimeout();
	}

	updateVideoTexture();
}

void GstVideo::onUpdateClient(const UpdateParams& up) {
	mGstreamerWrapper->update();

	checkStatus();
	checkOutOfBounds();

	updateVideoTexture();

	// The code below this is only for synchronization
	if (!mDoSyncronization) return;

	// If client tried to sync with server clock before it was ready, it can miss its opportunity
	// and stay un-synced until the next 'event' (scrub/pause, loop).
	// This code detects that condition, and re-initiates contact.
	if (mGstreamerWrapper->getBaseTime() > mGstreamerWrapper->getNetClockTime() &&
		mGstreamerWrapper->getState() == PLAYING) {
		play();
	}
}

void GstVideo::updateVideoTexture() {
	if (!mIsPrimaryStream) {
		if (mPrimaryStreams.find(mFilename) == mPrimaryStreams.end()) {
			mPrimaryStreams[mFilename] = this;
			mIsPrimaryStream		   = true;
			DS_LOG_INFO("[Stream] Promoted sprite=" << this << " wrapper=" << mGstreamerWrapper.get());
		}
	}

	if (!mIsPrimaryStream) return;

	if (!mGstreamerWrapper) {
		DS_LOG_WARNING("Gstreamer wrapper not available");
		return;
	}

	if (mGstreamerWrapper->hasVideo() && mGstreamerWrapper->isNewVideoFrame()) {

		if (mGstreamerWrapper->getWidth() != mVideoSize.x) {
			DS_LOG_WARNING_M("Different sizes detected for video and texture. Do not change the size of a video "
							 "sprite, use setScale to "
							 "enlarge. Widths: "
								 << getWidth() << " " << mGstreamerWrapper->getWidth(),
							 GSTREAMER_LOG);
			unloadVideo();
		} else {
			if (mOpenGlMode) {
				mFrameTexture = mGstreamerWrapper->getVideoTexture();
				if (mFrameTexture && mFrameTexture->getWidth() > 0) {
					mDrawable		  = true;
					mNeedsBatchUpdate = true;
				}

			} else {
				int videoDepth =
					mVideoSize.x * 4; // BGRA: therefore there is 4x8 bits per pixel, therefore 4 bytes per pixel.
				ci::SurfaceChannelOrder co = ci::SurfaceChannelOrder::BGRA;
				if (mColorType == kColorTypeSolid) {
					videoDepth = mVideoSize.x * 3;
					co		   = ci::SurfaceChannelOrder::BGR;
				} else if (mColorType == kColorTypeShaderTransform) {
					videoDepth = mVideoSize.x;
					co		   = ci::SurfaceChannelOrder::CHAN_RED;
				}

				unsigned char* dat = nullptr;

				dat = mGstreamerWrapper->getVideo();

				if (dat && mFrameTexture) {
					if (mColorType == kColorTypeShaderTransform) {

						if (mUFrameTexture && mVFrameTexture) {
							ci::Channel8u yChannel(mVideoSize.x, mVideoSize.y, mVideoSize.x, 1, dat);
							ci::Channel8u uChannel(mVideoSize.x / 2, mVideoSize.y / 2, mVideoSize.x / 2, 1,
												   dat + mVideoSize.x * mVideoSize.y);
							ci::Channel8u vChannel(mVideoSize.x / 2, mVideoSize.y / 2, mVideoSize.x / 2, 1,
												   dat + mVideoSize.x * mVideoSize.y +
													   mVideoSize.x * (mVideoSize.y / 4));

							mFrameTexture->update(yChannel);
							mUFrameTexture->update(uChannel);
							mVFrameTexture->update(vChannel);
						}

					} else {
						ci::Surface video_surface(dat, mVideoSize.x, mVideoSize.y, videoDepth, co);
						mFrameTexture->update(video_surface);
					}

					mDrawable = true;
				}
			}

			if (mPlaySingleFrame) {
				if (mSingleFrameStop) {
					stop();
				} else {
					pause();
				}
				mPlaySingleFrame = false;
				if (mPlaySingleFrameFunction) mPlaySingleFrameFunction();
				mPlaySingleFrameFunction = nullptr;
			}

			mBufferUpdateTimes.push_back(Poco::Timestamp().epochMicroseconds());
			if (mBufferUpdateTimes.size() > 10) {
				mBufferUpdateTimes.erase(mBufferUpdateTimes.begin());
			}
		}

		DS_LOG_VERBOSE(5, "GstVideo: New video frame gst fps:" << getVideoPlayingFramerate());
	}
}

GstVideo* GstVideo::getPrimaryStream() {
	if (mIsPrimaryStream) {
		return this;
	}
	//return the primary stream if it exists
	if (mPrimaryStreams.find(mFilename) != mPrimaryStreams.end()) {
		return mPrimaryStreams.at(mFilename);
	}
	return nullptr;
 }

void GstVideo::drawLocalClient() {
	if (!mGstreamerWrapper) {
		DS_LOG_WARNING("Gstreamer wrapper not available");
		return;
	}
	if (!getPrimaryStream()) {
		return;
	}

	auto frameTexture = getPrimaryStream()->mFrameTexture;
	auto uFrameTexture = getPrimaryStream()->mUFrameTexture;
	auto vFrameTexture = getPrimaryStream()->mVFrameTexture;

	if (frameTexture && mDrawable) {
		if (mOpenGlMode) {
			if (mSpriteShader.getName() == "base") {
				ci::gl::draw(frameTexture);
			} else {
				if (frameTexture) frameTexture->bind(0);

				if (mRenderBatch) {
					mRenderBatch->draw();
				} else {
					ci::gl::drawSolidRect(ci::Rectf(0.0f, 0.0f, mWidth, mHeight));
				}
				if (frameTexture) frameTexture->unbind();
			}
		} else if (mColorType == kColorTypeShaderTransform) {
			ci::gl::disableDepthRead();
			ci::gl::disableDepthWrite();

			if (frameTexture) frameTexture->bind(2);
			if (uFrameTexture) uFrameTexture->bind(3);
			if (vFrameTexture) vFrameTexture->bind(4);


			if (mRenderBatch) {
				mRenderBatch->draw();
			} else if (getPerspective()) {
				ci::gl::drawSolidRect(ci::Rectf(0.0f, mHeight, mWidth, 0.0f));
			} else {
				ci::gl::drawSolidRect(ci::Rectf(0.0f, 0.0f, mWidth, mHeight));
			}

			if (frameTexture) frameTexture->unbind(2);
			if (uFrameTexture) uFrameTexture->unbind(3);
			if (vFrameTexture) vFrameTexture->unbind(4);

		} else {
			if (getPerspective()) {
				// TODO
				// frameTexture->flip(true);
			}
			if (frameTexture) frameTexture->bind(0);

			if (mRenderBatch) {
				mRenderBatch->draw();
			} else {
				ci::gl::drawSolidRect(ci::Rectf(0.0f, 0.0f, mWidth, mHeight));
			}
			if (frameTexture) frameTexture->unbind();
		}

		DS_LOG_VERBOSE(6, "GstVideo drawing video frame");
	}
}

void GstVideo::setSize(float width, float height) {
	setScale(width / getWidth(), height / getHeight());
}

void GstVideo::enableOpenGlMode() {
	mOpenGlMode = true;
	mGstreamerWrapper->setOpenGlMode();
}

void GstVideo::setNVDecode(const bool nvDecode) {
	mGstreamerWrapper->setNVDecode(nvDecode);
	mNVDecode = nvDecode;
}

GstVideo& GstVideo::loadVideo(const std::string& filename) {
	const std::string _filename = (ds::Environment::expand(filename));

	if (_filename.empty()) {
		DS_LOG_WARNING_M("GstVideo::loadVideo received a blank filename. Cancelling load.", GSTREAMER_LOG);
		return *this;
	}

	doLoadVideo(_filename, filename);
	markAsDirty(mPathDirty);
	return *this;
}

GstVideo& GstVideo::loadVideoUrl(const std::string& filename) {
	if (filename.empty()) {
		DS_LOG_WARNING_M("GstVideo::loadVideoUrl received a blank url. Cancelling load.", GSTREAMER_LOG);
		return *this;
	}

	doLoadVideo(filename, filename);
	markAsDirty(mPathDirty);
	return *this;
}

GstVideo& GstVideo::setResourceId(const ds::Resource::Id& resourceId) {
	try {
		ds::Resource res;
		if (mEngine.getResources().get(resourceId, res)) {
			setResource(res);
		}
	} catch (const std::exception& ex) {
		DS_LOG_WARNING_M("GstVideo::loadVideo() ex=" << ex.what(), GSTREAMER_LOG);
	}

	return *this;
}

void GstVideo::setResource(const ds::Resource& resource) {
	const auto& resType = resource.getType();
	if (resType == ds::Resource::VIDEO_STREAM_TYPE || resType == ds::Resource::WEB_TYPE) {
		std::string path = resource.getAbsoluteFilePath();
		float		wid	 = resource.getWidth();
		float		hid	 = resource.getHeight();

		if (wid < 16.0f || hid < 16.0f) {
			DS_LOG_WARNING("GstVideo: video stream is less than 16 pixels on a side, increasing to 1080p");
			wid = 1920.0f;
			hid = 1080.0f;
		}

		if (resType == ds::Resource::VIDEO_STREAM_TYPE) {
			startStream(path, wid, hid);
		} else {
			loadVideoUrl(path);
		}
	} else {
		DS_LOG_VERBOSE(
			1, "Trying to load a resource on video that's maybe not a video: " << resource.getAbsoluteFilePath());
		Sprite::setSizeAll(resource.getWidth(), resource.getHeight(), mDepth);
		loadVideo(resource.getPortableFilePath());
	}
}

void GstVideo::setAutoRestartStream(bool autoRestart) {
	if (mGstreamerWrapper) {
		mGstreamerWrapper->setAutoRestartStream(autoRestart);
	}
}

bool GstVideo::thisInstancePlayable() {
	bool doLoad = true;
	if (!mPlayableInstances.empty()) {
		std::string thisInstance = mEngine.getAppInstanceName();
		doLoad					 = false;
		for (auto it = mPlayableInstances.begin(); it < mPlayableInstances.end(); ++it) {
			if ((*it) == thisInstance) {
				doLoad = true;
				break;
			}
		}
	}
	return doLoad;
}

void GstVideo::doLoadVideo(const std::string& filename, const std::string& portable_filename) {
	if (filename.empty()) {
		DS_LOG_WARNING_M("doLoadVideo aborting loading a video because of a blank filename.", GSTREAMER_LOG);
		if (mErrorFn) mErrorFn("Did not load a video because there was no filename.");
		return;
	}

	auto videoService = mEngine.getService<ds::gstreamer::GstVideoService>("gst_video");
	if (!videoService.getValidInstall()) {
		if (mErrorFn) {
			mErrorFn(videoService.getErrorMessage());
		}
	}

	mStreaming = false;

	// This allows apps to only load videos on certain client instances
	// The default is to load everything everywhere
	// If nothing has been specified, then load everywhere
	bool doLoad = thisInstancePlayable();

	VideoMetaCache::Type type(VideoMetaCache::ERROR_TYPE);

	try {
		int			videoWidth			= static_cast<int>(getWidth());
		int			videoHeight			= static_cast<int>(getHeight());
		bool		generateVideoBuffer = true;
		std::string colorSpace			= "";

		CACHE.getValues(filename, type, videoWidth, videoHeight, mCachedDuration, colorSpace);

		unregisterPrimaryStream();
		mFilename		  = filename;
		mPortableFilename = portable_filename;

		if (!doLoad) {
			mVideoSize.x = videoWidth;
			mVideoSize.y = videoHeight;
			setSizeAll(static_cast<float>(videoWidth), static_cast<float>(videoHeight), mDepth);
			setStatus(Status::STATUS_PLAYING);
			mServerOnlyMode = true;
			return;
		}

		mServerOnlyMode = false;

#ifndef _WIN64
		if (mEngine.getComputerInfo().getPhysicalMemoryUsedByProcess() > 800.0f) {
			setSizeAll(static_cast<float>(videoWidth), static_cast<float>(videoHeight), mDepth);
			DS_LOG_WARNING_M("doLoadVideo aborting loading a video because we're almost out of memory", GSTREAMER_LOG);
			if (mErrorFn) mErrorFn("Did not load a video because the system ran out of memory.");
			return;
		}
#endif

		if (type == VideoMetaCache::AUDIO_ONLY_TYPE) {
			generateVideoBuffer = false;
			mOutOfBoundsMuted	= false;
		}
		// if the video was set previously, clear out the shader so we don't multiple-set the shader
		// removeShaders();

		mDrawable = false;

		ColorType theColor = ColorType::kColorTypeTransparent;
		if (colorSpace == "4:2:0" && !mOpenGlMode) {
			theColor = ColorType::kColorTypeShaderTransform;
			std::string shaderName("yuv_colorspace_conversion");
			mSpriteShader.setShaders(yuv_vert, yuv_frag, shaderName); // , true);
			mSpriteShader.loadShaders();
			ds::gl::Uniform uniform;

			uniform.setInt("gsuTexture0", 2);
			uniform.setInt("gsuTexture1", 3);
			uniform.setInt("gsuTexture2", 4);
			uniform.applyTo(mSpriteShader.getShader());
		} else {
			setBaseShader(Environment::getAppFolder("data/shaders"), "base");
		}

		DS_LOG_VERBOSE(3, "GstVideo set color space to " << theColor);

		mNeedsBatchUpdate = true;

		bool hasAudioTrack = (type == VideoMetaCache::AUDIO_ONLY_TYPE || type == VideoMetaCache::VIDEO_AND_AUDIO_TYPE);

		mColorType = theColor;
		DS_LOG_INFO_M("GstVideo::doLoadVideo() movieOpen: " << filename, GSTREAMER_LOG);
		mGstreamerWrapper->open(filename, generateVideoBuffer, mGenerateAudioBuffer, theColor, videoWidth, videoHeight,
								hasAudioTrack, mCachedDuration);

		mVideoSize.x = mGstreamerWrapper->getWidth();
		mVideoSize.y = mGstreamerWrapper->getHeight();
		Sprite::setSizeAll(static_cast<float>(mVideoSize.x), static_cast<float>(mVideoSize.y), mDepth);

		applyMovieLooping();
		applyMovieVolume();
		applyMoviePan(mPan);

		mGstreamerWrapper->setVideoCompleteCallback([this](GStreamerWrapper*) {
			if (mVideoCompleteFn) mVideoCompleteFn();
			if (mEngine.getMode() == ds::ui::SpriteEngine::CLIENT_MODE) {
				mClientVideoCompleted = true;
			}
		});

		// TODO: add error callbacks to the server?
		mGstreamerWrapper->setErrorMessageCallback([this](const std::string& msg) {
			if (mErrorFn) mErrorFn(msg);
		});

		if (mDoSyncronization && mEngine.getMode() == ds::ui::SpriteEngine::CLIENTSERVER_MODE) {
			setNetClock();
		}

		setStatus(Status::STATUS_PLAYING);

	} catch (std::exception const& ex) {
		DS_LOG_ERROR_M("GstVideo::doLoadVideo() ex=" << ex.what(), GSTREAMER_LOG);
		return;
	}

	if (mGstreamerWrapper->getWidth() < 1.0f || mGstreamerWrapper->getHeight() < 1.0f) {
		if (type != VideoMetaCache::AUDIO_ONLY_TYPE) {
			DS_LOG_WARNING_M("GstVideo::doLoadVideo() Video is too small to be used or didn't load correctly! "
								 << filename << " " << getWidth() << " " << getHeight(),
							 GSTREAMER_LOG);
		}
		return;
	} else if (!mOpenGlMode) {
		ci::gl::Texture::Format fmt;

		if (mColorType == kColorTypeShaderTransform) {
			fmt.setInternalFormat(GL_RED);
			mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
			mUFrameTexture =
				ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
			mVFrameTexture =
				ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
		} else {
			mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
		}
	}
}

ci::vec2 GstVideo::getResolutionForCapture(std::string deviceName, ds::ui::SpriteEngine& engine) {
	if (!mDeviceResolutionMap.size()) {
		initCaptureResolutionMap(engine);
	}

	if (mDeviceResolutionMap.find(deviceName) == mDeviceResolutionMap.end()) {
		return ci::vec2(1920, 1080);
	}

	return mDeviceResolutionMap[deviceName];
}

void GstVideo::initCaptureResolutionMap(ds::ui::SpriteEngine& engine) {
	// <setting name="devices:resolution_map" value="some_name:1920x1080, some_id:1280x720" type="string" />
	mDeviceResolutionMap.clear();
	auto fullMapString = engine.getEngineSettings().getString("devices:resolution_map", 0, "");
	if (fullMapString.empty()) {
		return;
	}
	auto mapEntryStrings = ds::split(fullMapString, ",", true);
	for (auto mapEntry : mapEntryStrings) {
		auto nameResolutionStrings = ds::split(mapEntry, ":");
		if (nameResolutionStrings.size() != 2) {
			continue;
		}
		auto name			   = nameResolutionStrings[0];
		auto resolutionStrings = ds::split(nameResolutionStrings[1], "x");
		if (resolutionStrings.size() != 2) {
			continue;
		}
		auto resolution			   = ci::vec2(atoi(resolutionStrings[0].c_str()), atoi(resolutionStrings[1].c_str()));
		mDeviceResolutionMap[name] = resolution;
	}
}

void GstVideo::startStream(const std::string& streamingPipeline, const float videoWidth, const float videoHeight, const bool usePrimary) {

	if (streamingPipeline.empty()) {
		DS_LOG_WARNING_M("GstVideo::startStream aborting starting streaming because of a blank pipeline.",
						 GSTREAMER_LOG);
		return;
	}

	//check if we already have a stream for this pipeline.
	if (streamingPipeline != mFilename) unregisterPrimaryStream();
	auto primaryStreamItr = mPrimaryStreams.find(streamingPipeline);
	if (usePrimary && primaryStreamItr != mPrimaryStreams.end()) {
		const auto* primary = primaryStreamItr->second;
		if (primary == this) return;
		DS_LOG_INFO("[Stream] Sharing primary=" << primary << " sprite=" << this
					<< " wrapper=" << primary->mGstreamerWrapper.get());
		mGstreamerWrapper  = primary->mGstreamerWrapper;
		mUsePrimaryTexture = true;
		mIsPrimaryStream   = false;
		mStreaming		   = true;
		mDrawable		   = true;
		mFilename		   = streamingPipeline;
		mPortableFilename  = streamingPipeline;
		// A promoted viewer will upload frames from this same negotiated stream.
		mVideoSize		   = primary->mVideoSize;
		mColorType		   = ColorType::kColorTypeShaderTransform;
		
		std::string name("yuv_colorspace_conversion");
		mSpriteShader.setShaders(yuv_vert, yuv_frag, name); // , true);
		mSpriteShader.loadShaders();
		ds::gl::Uniform uniform;

		uniform.setInt("gsuTexture0", 2);
		uniform.setInt("gsuTexture1", 3);
		uniform.setInt("gsuTexture2", 4);
		uniform.applyTo(mSpriteShader.getShader());

		mNeedsBatchUpdate = true;
		setSizeAll(static_cast<float>(mVideoSize.x), static_cast<float>(mVideoSize.y), mDepth);
		setStatus(Status::STATUS_PLAYING);

		ci::gl::Texture::Format fmt;
		if (mColorType == kColorTypeShaderTransform) {
			fmt.setInternalFormat(GL_RED);
			mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
			mUFrameTexture =
				ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
			mVFrameTexture =
				ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
		} else {
			mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
		}

		// Avoid picking a particular sprite to call back to here, since multiple are sharing this wrapper. If the one
		// that set the callback gets killed this can lead to a crash
		// Instead lets just clear the callback (for now... Is there a better solution out there?)
		mGstreamerWrapper->setErrorMessageCallback(nullptr); 

		return;
	}

	//mGstreamerWrapper->getClosestResolution("OV02C10", 3840, 2160);

	if (videoWidth < 16.0f || videoHeight < 16.0f) {
		DS_LOG_WARNING_M(
			"GstVideo::startStream aborting streaming cause of too small a size. Must be > 16 pixels on a side.",
			GSTREAMER_LOG);
		return;
	}

	setBaseShader(Environment::getAppFolder("data/shaders"), "base");

	mDrawable		  = false;
	mStreaming		  = true;
	mIsPrimaryStream  = true;
	mFilename		  = streamingPipeline;
	mPortableFilename = streamingPipeline;
	mVideoSize.x	  = (int)floorf(videoWidth);
	mVideoSize.y	  = (int)floorf(videoHeight);
	markAsDirty(mPathDirty);

	bool doLoad = thisInstancePlayable();
	if (!doLoad) {
		setSizeAll(videoWidth, videoHeight, mDepth);
		setStatus(Status::STATUS_PLAYING);
		mServerOnlyMode = true;
		return;
	}

	mOutOfBoundsMuted = true;
	mColorType		  = ColorType::kColorTypeShaderTransform;
	std::string name("yuv_colorspace_conversion");
	mSpriteShader.setShaders(yuv_vert, yuv_frag, name); // , true);
	mSpriteShader.loadShaders();
	ds::gl::Uniform uniform;

	uniform.setInt("gsuTexture0", 2);
	uniform.setInt("gsuTexture1", 3);
	uniform.setInt("gsuTexture2", 4);
	uniform.applyTo(mSpriteShader.getShader());

	mNeedsBatchUpdate = true;

	DS_LOG_INFO_M("GstVideo::startStream() " << streamingPipeline, GSTREAMER_LOG);
	if (!mGstreamerWrapper->openStream(streamingPipeline, (int)floorf(videoWidth), (int)floorf(videoHeight),
									   mStreamingLatency)) {
		DS_LOG_WARNING_M("GstVideo::startStream() aborting cause of a problem.", GSTREAMER_LOG);
		return;
	}

	mVideoSize.x = mGstreamerWrapper->getWidth();
	mVideoSize.y = mGstreamerWrapper->getHeight();

	Sprite::setSizeAll(static_cast<float>(mVideoSize.x), static_cast<float>(mVideoSize.y), mDepth);

	applyMovieVolume();

	setStatus(Status::STATUS_PLAYING);

	mGstreamerWrapper->setErrorMessageCallback([this](const std::string& msg) {
		if (mErrorFn) mErrorFn(msg);
	});

	ci::gl::Texture::Format fmt;
	if (mColorType == kColorTypeShaderTransform) {
		fmt.setInternalFormat(GL_RED);
		mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
		mUFrameTexture =
			ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
		mVFrameTexture =
			ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
	} else {
		mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
	}
	mPrimaryStreams[mFilename] = this;
	DS_LOG_INFO("[Stream] Opened primary=" << this << " wrapper=" << mGstreamerWrapper.get()
				<< " size=" << mVideoSize.x << "x" << mVideoSize.y);
}

void GstVideo::parseLaunch(const std::string& fullPipeline, const int videoWidth, const int videoHeight,
						   const ColorType colorSpace, const std::string& videoSinkName /*= "appsink0"*/,
						   const std::string& volumeElementName /*= "volume0"*/,
						   const double		  secondsDuration /*= -1*/) {

	if (fullPipeline.empty()) {
		DS_LOG_WARNING_M("GstVideo::parseLaunch aborting loading a video because of a blank gstreamer pipeline.",
						 GSTREAMER_LOG);
		if (mErrorFn) mErrorFn("Did not load a video because there was no pipeline.");
		return;
	}

	auto videoService = mEngine.getService<ds::gstreamer::GstVideoService>("gst_video");
	if (!videoService.getValidInstall()) {
		if (mErrorFn) {
			mErrorFn(videoService.getErrorMessage());
		}
	}

	unregisterPrimaryStream();
	mStreaming		  = false;
	mNeedsBatchUpdate = true;
	mDrawable		  = false;
	mColorType		  = colorSpace;

	if (mColorType == ColorType::kColorTypeShaderTransform) {
		std::string shaderName("yuv_colorspace_conversion");
		mSpriteShader.setShaders(yuv_vert, yuv_frag, shaderName); // , true);
		mSpriteShader.loadShaders();
		ds::gl::Uniform uniform;

		uniform.setInt("gsuTexture0", 2);
		uniform.setInt("gsuTexture1", 3);
		uniform.setInt("gsuTexture2", 4);
		uniform.applyTo(mSpriteShader.getShader());
	} else {
		setBaseShader(Environment::getAppFolder("data/shaders"), "base");
	}


	DS_LOG_INFO_M("GstVideo::parseLaunch() pipeline: " << fullPipeline, GSTREAMER_LOG);
	mGstreamerWrapper->parseLaunch(fullPipeline, videoWidth, videoHeight, (int)mColorType, videoSinkName,
								   volumeElementName, secondsDuration);

	mVideoSize.x = mGstreamerWrapper->getWidth();
	mVideoSize.y = mGstreamerWrapper->getHeight();
	Sprite::setSizeAll(static_cast<float>(mVideoSize.x), static_cast<float>(mVideoSize.y), mDepth);

	applyMovieLooping();
	applyMovieVolume();
	applyMoviePan(mPan);

	mGstreamerWrapper->setVideoCompleteCallback([this](GStreamerWrapper*) {
		if (mVideoCompleteFn) mVideoCompleteFn();
		if (mEngine.getMode() == ds::ui::SpriteEngine::CLIENT_MODE) {
			mClientVideoCompleted = true;
		}
	});

	// TODO: add error callbacks to the server?
	mGstreamerWrapper->setErrorMessageCallback([this](const std::string& msg) {
		if (mErrorFn) mErrorFn(msg);
	});

	if (mDoSyncronization && mEngine.getMode() == ds::ui::SpriteEngine::CLIENTSERVER_MODE) {
		setNetClock();
	}

	setStatus(Status::STATUS_PLAYING);


	if (mGstreamerWrapper->getWidth() < 1.0f || mGstreamerWrapper->getHeight() < 1.0f) {
		// this is ok
	} else {
		ci::gl::Texture::Format fmt;

		if (mColorType == kColorTypeShaderTransform) {
			fmt.setInternalFormat(GL_RED);
			mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
			mUFrameTexture =
				ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
			mVFrameTexture =
				ci::gl::Texture::create(static_cast<int>(getWidth() / 2.0f), static_cast<int>(getHeight() / 2.0f), fmt);
		} else {
			mFrameTexture = ci::gl::Texture::create(static_cast<int>(getWidth()), static_cast<int>(getHeight()), fmt);
		}
	}
}

void GstVideo::setLooping(const bool on) {
	mLooping = on;
	applyMovieLooping();
	markAsDirty(mLoopingDirty);
}

bool GstVideo::getIsLooping() const {
	return mLooping;
}

void GstVideo::setMute(const bool doMute) {
	mMuted = doMute;
	applyMovieVolume();
	markAsDirty(mMuteDirty);
}

bool GstVideo::getIsMuted() const {
	return mMuted;
}

void GstVideo::setVolume(float volume) {
	if (approxEqual(mVolume, volume)) return;
	
	Sprite::setVolume(volume);
	applyMovieVolume();

	markAsDirty(mVolumeDirty);
}

void GstVideo::setPan(const float pan) {
	if (mPan == pan) return;

	mPan = pan;
	applyMoviePan(mPan);
	markAsDirty(mPanDirty);
}

float GstVideo::getPan() const {
	return mPan;
}

void GstVideo::play() {
	mServerPlayStatus = Status::STATUS_PLAYING;
	if (mServerOnlyMode) {
		markAsDirty(mStatusDirty);
		return;
	} else {
		mGstreamerWrapper->play();
	}

	// If movie not yet loaded, remember to play it later once it has
	if (!mGstreamerWrapper->hasVideo()) {
		mShouldPlay = true;
	}

	markAsDirty(mBaseTimeDirty);
	markAsDirty(mSeekTimeDirty);
}

void GstVideo::stop() {
	mServerPlayStatus = Status::STATUS_STOPPED;
	mShouldPlay		  = false;
	if (mServerOnlyMode) {
		markAsDirty(mStatusDirty);
	} else {
		mGstreamerWrapper->stop();
	}
}

void GstVideo::pause() {
	mServerPlayStatus = Status::STATUS_PAUSED;
	mShouldPlay		  = false;
	if (mServerOnlyMode) {
		markAsDirty(mStatusDirty);
	} else {
		mGstreamerWrapper->pause();
	}

	markAsDirty(mSeekTimeDirty);
}

bool GstVideo::getIsPlaying() const {
	if (mServerOnlyMode) {
		return mServerPlayStatus == Status::STATUS_PLAYING;
	}

	if (mGstreamerWrapper->getState() == PLAYING) {
		return true;
	} else {
		return false;
	}
}

double GstVideo::getDuration() const {
	if (mServerOnlyMode) {
		return mServerDuration;
	}

	double gstDur = mGstreamerWrapper->getDurationInMs();

	// if gstreamer hasn't found the duration or the video hasn't been loaded yet, use the cached value
	if (gstDur < 1) {
		gstDur = mCachedDuration;
	} else {
		gstDur /= 1000.0;
	}
	return gstDur;
}

double GstVideo::getCurrentTime() const {
	if (mServerOnlyMode) {
		return mServerPosition * mServerDuration;
	}
	return mGstreamerWrapper->getPosition() * getDuration();
}

void GstVideo::seekTime(const double t) {
	if (mServerOnlyMode) {
		mServerPosition = t / mServerDuration;
	} else {
		mGstreamerWrapper->setTimePositionInMs(t * 1000.0);
	}
	markAsDirty(mPosDirty);
}

double GstVideo::getCurrentPosition() const {
	if (mServerOnlyMode) {
		return mServerPosition;
	}
	return mGstreamerWrapper->getPosition();
}

void GstVideo::seekPosition(const double t) {
	if (mServerOnlyMode) {
		mServerPosition = t;
	} else {
		mGstreamerWrapper->setPosition(t);
	}
	markAsDirty(mPosDirty);
}

void GstVideo::setStatus(const int code) {
	mServerPlayStatus = code;

	if (code == mStatus.mCode) return;

	mStatus.mCode  = code;
	mStatusChanged = true;

	markAsDirty(mStatusDirty);
}

void GstVideo::applyMovieVolume() {
	if (mMuted || (mAllowOutOfBoundsMuted && mOutOfBoundsMuted) || mEngineMuted) {
		mGstreamerWrapper->setVolume(0.0f);
	} else {
		mGstreamerWrapper->setVolume(mVolume);
	}
}

void GstVideo::applyMoviePan(const float pan) {
	mGstreamerWrapper->setPan(pan);
}

void GstVideo::applyMovieLooping() {
	if (mLooping) {
		mGstreamerWrapper->setLoopMode(LOOP);
	} else {
		mGstreamerWrapper->setLoopMode(NO_LOOP);
	}
}

void GstVideo::setStreamingLatency(const uint64_t latencyNs) {
	mStreamingLatency = latencyNs;

	if (mGstreamerWrapper) {
		mGstreamerWrapper->setStreamingLatency(latencyNs);
	}
}

void GstVideo::unloadVideo(const bool clearFrame) {
	unregisterPrimaryStream();
	mGstreamerWrapper->stop();
	mGstreamerWrapper->close();
	mFilename.clear();

	if (clearFrame) {
		mFrameTexture.reset();
	}
}

void GstVideo::setStatusCallback(const std::function<void(const Status&)>& fn) {
	mStatusFn = fn;
}

void GstVideo::setErrorCallback(const std::function<void(const std::string& errorMessage)>& func) {
	mErrorFn = func;
}

void GstVideo::setVideoCompleteCallback(const std::function<void()>& func) {
	mVideoCompleteFn = func;
}

void GstVideo::setAutoStart(const bool doAutoStart) {
	// do not check for mAutoStart == doAutoStart. There is no
	// correlation between them. mAutoStart is a cache value. Might be out of sync.
	mAutoStart = doAutoStart;
	mGstreamerWrapper->setStartPlaying(mAutoStart);
}

bool GstVideo::getAutoStart() const {
	return mAutoStart;
}

void GstVideo::stopAfterNextLoop() {
	mGstreamerWrapper->stopOnLoopComplete();
}

void GstVideo::checkStatus() {
	if (mStatusChanged) {
		mStatusFn(mStatus);
		mStatusChanged = false;

		DS_LOG_VERBOSE(4, "GstVideo status changed to " << mStatus.mCode);
	}

	if (mGstreamerWrapper->getState() == STOPPED && mStatus != Status::STATUS_STOPPED) {
		setStatus(Status::STATUS_STOPPED);
	} else if (mGstreamerWrapper->getState() == PLAYING && mStatus != Status::STATUS_PLAYING) {
		setStatus(Status::STATUS_PLAYING);
	} else if (mGstreamerWrapper->getState() == PAUSED && mStatus != Status::STATUS_PAUSED) {
		setStatus(Status::STATUS_PAUSED);
	}

	if (mStatus != Status::STATUS_PLAYING && mGstreamerWrapper->hasVideo() && mShouldPlay) {
		play();
		mShouldPlay = false;
	}
}
void GstVideo::setNetClock() {
	if (!mDoSyncronization || mStreaming) return;

	if (mIpAddress.empty()) {
		ds::network::networkInfo Networki = ds::network::networkInfo();
		mIpAddress						  = Networki.getAddress();
	}
	if (mEngine.getMode() == ds::ui::SpriteEngine::STANDALONE_MODE) {
		// NOTHIN
	} else if (mEngine.getMode() == ds::ui::SpriteEngine::SERVER_MODE) {
		mServerOnlyMode = true;
	} else if (mEngine.getMode() == ds::ui::SpriteEngine::CLIENTSERVER_MODE) {
		// Read port from settings file if available.  Otherwise, pick default.
		static int newPort = mEngine.getEngineSettings().getInt("gstVideo:netclock:port", 0, DEFAULT_PORT);
		if (newPort == 0) {
			newPort = DEFAULT_PORT;
		}
		// Assign new port if this is a new instance.  Otherwise, keep the same
		if (mNetPort < 0) {
			newPort++;
		}
		mNetPort = newPort - 1;

		mGstreamerWrapper->setServerNetClock(true, mIpAddress, mNetPort, mNetClock, mBaseTime);

		markAsDirty(mSyncDirty);
	} else if (mEngine.getMode() == ds::ui::SpriteEngine::CLIENT_MODE) {
		if (mNetPort > -1) {
			// Wait for server to initiate contact
			mGstreamerWrapper->setClientNetClock(false, mIpAddress, mNetPort, mNetClock, mBaseTime);
		}
	}
}


void GstVideo::checkOutOfBounds() {
	if (!inBounds()) {
		if (!mOutOfBoundsMuted) {

			DS_LOG_VERBOSE(3, "GstVideo muting due to out of bounds ");
			mGstreamerWrapper->setVolume(0.0f);
			mOutOfBoundsMuted = true;
		}
		return;
	} else if (mOutOfBoundsMuted) {
		DS_LOG_VERBOSE(3, "GstVideo unmuting due to back in bounds ");
		mOutOfBoundsMuted = false;
		applyMovieVolume();
	}
}

const GstVideo::Status& GstVideo::getCurrentStatus() const {
	if (mServerOnlyMode) {
		return mServerPlayStatus;
	}
	return mStatus;
}

const std::string& GstVideo::getLoadedFilename() const {
	return mFilename;
}

void GstVideo::writeAttributesTo(DataBuffer& buf) {
	Sprite::writeAttributesTo(buf);

	// Add the "do sync" property before setting the path, so the client knows if it needs to sync or not
	if (mDirty.has(mDoSyncDirty)) {
		buf.add(mDoSyncAtt);
		buf.add(mDoSyncronization);
	}

	// Add the instances before setting the path in case the client shouldn't play it
	if (mDirty.has(mInstancesDirty)) {
		int numOfInstances = (int)mPlayableInstances.size();
		buf.add(mInstancesAtt);
		buf.add(numOfInstances);
		for (auto it = mPlayableInstances.begin(); it < mPlayableInstances.end(); ++it) {
			buf.add((*it));
		}
	}

	if (mDirty.has(mPathDirty)) {
		buf.add(mPathAtt);
		buf.add(mGenerateAudioBuffer);
		buf.add(mStreaming);
		buf.add(mPortableFilename);
		if (mStreaming) {
			buf.add(mVideoSize.x);
			buf.add(mVideoSize.y);
		}
	}

	if (mDirty.has(mAutoStartDirty)) {
		buf.add(mAutoStartAtt);
		buf.add(getAutoStart());
	}

	if (mDirty.has(mVolumeDirty)) {
		buf.add(mVolumeAtt);
		buf.add(getVolume());
	}

	if (mDirty.has(mLoopingDirty)) {
		buf.add(mLoopingAtt);
		buf.add(getIsLooping());
	}

	if (mDirty.has(mVolumeDirty)) {
		buf.add(mVolumeAtt);
		buf.add(getVolume());
	}

	if (mDirty.has(mPanDirty)) {
		buf.add(mPanAtt);
		buf.add(getPan());
	}

	if (mDirty.has(mMuteDirty)) {
		buf.add(mMuteAtt);
		buf.add(getIsMuted());
	}

	if (mDirty.has(mSyncDirty)) {
		buf.add(mSyncAtt);
		buf.add(mNetPort);
		buf.add(mBaseTime);
		buf.add(mNetClock);
		buf.add(mIpAddress);
	}

	if (mDirty.has(mBaseTimeDirty)) {
		mBaseTime = mGstreamerWrapper->getBaseTime();
		buf.add(mUpdateBaseTimeAtt);
		buf.add(mBaseTime);
	}

	if (mDirty.has(mSeekTimeDirty)) {
		mSeekTime = mGstreamerWrapper->getSeekTime();
		buf.add(mUpdateSeekTimeAtt);
		buf.add(mSeekTime);
	}

	if (mDirty.has(mSeekDirty)) {
		mSeekTime = mGstreamerWrapper->getSeekTime();
		buf.add(mSeekAtt);
		buf.add(mSeekTime);
	}

	if (mDirty.has(mStatusDirty)) {
		buf.add(mStatusAtt);
		if (mServerOnlyMode) {
			buf.add(mServerPlayStatus);
		} else {
			buf.add(getCurrentStatus().mCode);
		}
	}

	// Some things we don't want to  do on initialization.
	auto isReset = mDirty.getMaskValue() & 0x80000000;
	if (!isReset && mDirty.has(mPosDirty)) {
		buf.add(mPosAtt);
		buf.add(getCurrentPosition());
	}
}

void GstVideo::readAttributeFrom(const char attrid, DataBuffer& buf) {
	if (attrid == mPathAtt) {
		mGenerateAudioBuffer = buf.read<bool>();
		mStreaming			 = buf.read<bool>();
		auto video_path		 = buf.read<std::string>();
		if (mStreaming) {
			int vidWidth  = buf.read<int>();
			int vidHeight = buf.read<int>();
			startStream(video_path, (float)vidWidth, (float)vidHeight);
		} else {
			if (getLoadedFilename() != video_path) {
				loadVideo(video_path);
			}
		}
	} else if (attrid == mAutoStartAtt) {
		auto auto_start = buf.read<bool>();

		if (getAutoStart() != auto_start) setAutoStart(auto_start);
	} else if (attrid == mLoopingAtt) {
		auto is_looping = buf.read<bool>();
		if (getIsLooping() != is_looping) setLooping(is_looping);
	} else if (attrid == mMuteAtt) {
		auto is_muted = buf.read<bool>();
		setMute(is_muted);
	} else if (attrid == mVolumeAtt) {
		auto volume_level = buf.read<float>();
		if (getVolume() != volume_level) setVolume(volume_level);
	} else if (attrid == mPanAtt) {
		auto pan = buf.read<float>();
		setPan(pan);
	} else if (attrid == mPosAtt) {
		auto server_video_pos = buf.read<double>();
		seekPosition(server_video_pos);
	} else if (attrid == mStatusAtt) {
		checkStatus();
		auto status_code = buf.read<int>();
		if (getCurrentStatus() != status_code) {
			if (status_code == GstVideo::Status::STATUS_PAUSED) {
				pause();
			} else if (status_code == GstVideo::Status::STATUS_STOPPED) {
				stop();
			} else if (status_code == GstVideo::Status::STATUS_PLAYING) {
				play();
			}
		}
	} else if (attrid == mSyncAtt) {
		mNetPort  = buf.read<int>();
		mBaseTime = buf.read<uint64_t>();

		mNetClock  = buf.read<uint64_t>();
		mIpAddress = buf.read<std::string>();
		setNetClock();
	} else if (attrid == mDoSyncAtt) {
		mDoSyncronization = buf.read<bool>();
		if (mDoSyncronization) {
			setNetClock();
		}
	} else if (attrid == mUpdateSeekTimeAtt) {
		mSeekTime = buf.read<uint64_t>();
		mGstreamerWrapper->setSeekTime(mSeekTime);
	} else if (attrid == mUpdateBaseTimeAtt) {
		mBaseTime = buf.read<uint64_t>();
		mGstreamerWrapper->setPipelineBaseTime(mBaseTime);
	} else if (attrid == mSeekAtt) {
		mSeekTime = buf.read<uint64_t>();
		mGstreamerWrapper->seekFrame(mSeekTime);
	} else if (attrid == mUpdateAtt) {
		mBaseTime = buf.read<uint64_t>();
		mSeekTime = buf.read<uint64_t>();
		mGstreamerWrapper->setSeekTime(mSeekTime);
		mGstreamerWrapper->setPipelineBaseTime(mBaseTime);
		mGstreamerWrapper->setTimePositionInNs(mSeekTime);
	} else if (attrid == mInstancesAtt) {
		int numOfInstances = buf.read<int>();
		for (int i = 0; i < numOfInstances; i++) {
			mPlayableInstances.push_back(buf.read<std::string>());
		}
	} else {
		Sprite::readAttributeFrom(attrid, buf);
	}
}

void GstVideo::writeClientAttributesTo(ds::DataBuffer& buf) {
	// This means that we're a client that didn't actually load any video, so no need to write any data back to the
	// server I know it's confusing that clients can be in server-only mode, but here we are
	if (mServerOnlyMode || mStreaming) {
		return;
	}

	if (mClientVideoCompleted) {
		ds::ScopedClientAtts scope(buf, getId());
		buf.add(mClientCompleteAtt);
		buf.add(ds::TERMINATOR_CHAR);
		mClientVideoCompleted = false;
	}

	if (!getIsPlaying()) {
		return;
	}

	{
		ds::ScopedClientAtts scope(buf, getId());
		buf.add(mStatusAtt);
		float curPos = static_cast<float>(getCurrentPosition());
		// floating point errors can put this slightly above or below zero
		if (curPos < 0.0f) curPos = 0.0f;
		if (curPos > 1.0f) curPos = 1.0f;
		buf.add(curPos); // position is really all we need, right?
		buf.add(ds::TERMINATOR_CHAR);
	}
}

void GstVideo::readClientAttributeFrom(const char attributeId, ds::DataBuffer& buf) {
	// If we're getting stuff back from clients, then we probably know what it is
	// But make sure, cause anything else would be an error
	if (attributeId == mStatusAtt) {
		const float clientPos = buf.read<float>();
		mServerPosition		  = clientPos;
	} else if (attributeId == mClientCompleteAtt && mVideoCompleteFn && mServerOnlyMode) {
		mVideoCompleteFn();
	} else {
		DS_LOG_WARNING("Got an unexpected attribute back when reading client attributes. Probably a network packet "
					   "error. Attribute="
					   << attributeId);
	}
}

double GstVideo::getCurrentTimeMs() const {
	return mGstreamerWrapper->getCurrentTimeInMs();
}

void GstVideo::playAFrame(double time_ms, const std::function<void()>& fn, const bool stopAfterFrame) {
	DS_LOG_VERBOSE(3, "GstVideo playing a single frame at time " << time_ms << " and stopAfterFrame is "
																 << stopAfterFrame);
	mPlaySingleFrame		 = true;
	mPlaySingleFrameFunction = fn;
	mSingleFrameStop		 = stopAfterFrame;
	if (!getIsPlaying()) {
		play();
	}

	if (time_ms >= 0.0) {
		seekTime(time_ms);
	}
}

void GstVideo::enablePlayingAFrame(bool on /*= true*/) {
	if (mPlaySingleFrame == on) return;
	mPlaySingleFrame = on;
}

bool GstVideo::isPlayingAFrame() const {
	return mPlaySingleFrame;
}

bool GstVideo::getAutoExtendIdle() const {
	return mAutoExtendIdle;
}

void GstVideo::setAutoExtendIdle(const bool doAutoextend) {
	mAutoExtendIdle = doAutoextend;
}

void GstVideo::setAllowOutOfBoundsMuted(const bool allowMuted) {
	mAllowOutOfBoundsMuted = allowMuted;
	applyMovieVolume();
}

void GstVideo::setAudioDevices(std::vector<GstAudioDevice>& audioDevices) {
	mGstreamerWrapper->setAudioDevices(audioDevices);
}

void GstVideo::setAudioDeviceVolume(GstAudioDevice& deviceWithVolume) {
	mGstreamerWrapper->setAudioDeviceVolume(deviceWithVolume);
}

void GstVideo::setAudioDevicePan(GstAudioDevice& deviceWithPan) {
	mGstreamerWrapper->setAudioDevicePan(deviceWithPan);
}


void GstVideo::setSpeed(const float speed) {
	if (mGstreamerWrapper)
		mGstreamerWrapper->setSpeed(speed);
	else {
		DS_LOG_WARNING("Unable to set video speed, no GstreamerWrapper");
	}
}

float GstVideo::getSpeed() const {
	if (mGstreamerWrapper)
		return mGstreamerWrapper->getSpeed();
	else
		return 1.f;
}

void GstVideo::setPlayDirection(const bool forwards) {
	if (mGstreamerWrapper) {
		if (forwards) {
			mGstreamerWrapper->setDirection(PlayDirection::FORWARD);
		} else {
			mGstreamerWrapper->setDirection(PlayDirection::BACKWARD);
		}
	} else {
		DS_LOG_WARNING("Unable to set video direction, no GstreamerWrapper");
	}
}

bool GstVideo::getPlayDirection() {
	if (mGstreamerWrapper) {
		return mGstreamerWrapper->getDirection() == PlayDirection::FORWARD;
	}
	return true;
}

GstVideo::Status::Status(int code) {
	mCode = code;
}

bool GstVideo::Status::operator==(int status) const {
	return mCode == status;
}

bool GstVideo::Status::operator!=(int status) const {
	return mCode != status;
}

} // namespace ds::ui
