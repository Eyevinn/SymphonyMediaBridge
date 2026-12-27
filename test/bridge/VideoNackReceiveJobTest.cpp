#include "bridge/engine/VideoNackReceiveJob.h"
#include "bridge/engine/PacketCache.h"
#include "bridge/engine/RtpVideoRewriter.h"
#include "bridge/engine/SsrcOutboundContext.h"
#include "jobmanager/JobManager.h"
#include "memory/PacketPoolAllocator.h"
#include "rtp/RtpHeader.h"
#include "test/bridge/DummyRtcTransport.h"
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <thread>
#include <vector>

namespace
{

static const uint32_t mediaSsrc = 12345;
static const uint32_t rtxSsrc = 54321;
static const uint32_t senderSsrc = 11111;

// SsrcOutboundContext keeps a reference to its RtpMap
const bridge::RtpMap vp8RtpMap(bridge::RtpMap::Format::VP8);
const bridge::RtpMap h264RtpMap(bridge::RtpMap::Format::H264);
const bridge::RtpMap rtxRtpMap(bridge::RtpMap::Format::RTX);

// Records the original sequence number (OSN) of every retransmitted packet
class RtxRecordingTransport : public DummyRtcTransport
{
public:
    using DummyRtcTransport::DummyRtcTransport;

    void protectAndSend(memory::UniquePacket packet) override
    {
        const auto rtpHeader = rtp::RtpHeader::fromPacket(*packet);
        ASSERT_NE(nullptr, rtpHeader);
        EXPECT_EQ(rtxSsrc, rtpHeader->ssrc.get());
        EXPECT_EQ(rtxRtpMap.payloadType, rtpHeader->payloadType);

        const auto payload = rtpHeader->getPayload();
        retransmitted.push_back((static_cast<uint16_t>(payload[0]) << 8) | payload[1]);
    }

    std::vector<uint16_t> retransmitted;
};

} // namespace

class VideoNackReceiveJobTest : public ::testing::Test
{
    void SetUp() override
    {
        _timers = std::make_unique<jobmanager::TimerQueue>(4096 * 8);
        _jobManager = std::make_unique<jobmanager::JobManager>(*_timers);
        _jobQueue = std::make_unique<jobmanager::JobQueue>(*_jobManager);
        _transport = std::make_unique<RtxRecordingTransport>(*_jobQueue);

        _allocator = std::make_unique<memory::PacketPoolAllocator>(16, "VideoNackReceiveJobTest");
        _mainOutboundContext = std::make_unique<bridge::SsrcOutboundContext>(mediaSsrc, *_allocator, vp8RtpMap);
        _rtxOutboundContext = std::make_unique<bridge::SsrcOutboundContext>(rtxSsrc, *_allocator, rtxRtpMap);

        _packetCache = std::make_unique<bridge::PacketCache>("VideoNackReceiveJobTest", mediaSsrc);
        _mainOutboundContext->packetCache.set(_packetCache.get());
    }

    void TearDown() override
    {
        _mainOutboundContext.reset();
        _rtxOutboundContext.reset();

        auto thread = std::make_unique<jobmanager::WorkerThread>(*_jobManager, true);
        _jobQueue.reset();
        _timers->stop();
        _jobManager->stop();
        thread->stop();
        _jobManager.reset();
    }

protected:
    // Rewrites and caches a packet the same way as VideoForwarderRewriteAndSendJob does
    void forwardVideoPacket(const uint32_t extendedSequenceNumber, const bool isKeyFrame)
    {
        auto packet = memory::makeUniquePacket(*_allocator);
        ASSERT_TRUE(packet);
        std::memset(packet->get(), 0, 100);
        packet->setLength(100);
        auto rtpHeader = rtp::RtpHeader::create(*packet);
        rtpHeader->ssrc = senderSsrc;
        rtpHeader->sequenceNumber = extendedSequenceNumber & 0xFFFFu;

        uint32_t rewrittenSequenceNumber = 0;
        const uint64_t timestamp = utils::Time::getAbsoluteTime();
        if (_mainOutboundContext->rtpMap.format == bridge::RtpMap::Format::H264)
        {
            // VideoForwarderRewriteAndSendJob does not record key frames for H264, see its call to rewriteH264
            ASSERT_TRUE(bridge::RtpVideoRewriter::rewriteH264(*_mainOutboundContext,
                *packet,
                extendedSequenceNumber,
                "",
                rewrittenSequenceNumber,
                timestamp));
        }
        else
        {
            ASSERT_TRUE(bridge::RtpVideoRewriter::rewriteVp8(*_mainOutboundContext,
                *packet,
                extendedSequenceNumber,
                "",
                rewrittenSequenceNumber,
                timestamp,
                isKeyFrame));
        }

        ASSERT_EQ(extendedSequenceNumber, rewrittenSequenceNumber);
        ASSERT_TRUE(_packetCache->add(*packet, rtpHeader->sequenceNumber));
    }

    void forwardVideoPackets(const uint32_t first, const uint32_t last)
    {
        for (uint32_t i = first; i <= last; ++i)
        {
            forwardVideoPacket(i, false);
        }
    }

    std::vector<uint16_t> nack(const uint16_t pid, const uint16_t blp)
    {
        _transport->retransmitted.clear();
        bridge::VideoNackReceiveJob(*_rtxOutboundContext,
            *_transport,
            *_mainOutboundContext,
            pid,
            blp,
            utils::Time::getAbsoluteTime(),
            0)
            .run();
        return _transport->retransmitted;
    }

    std::unique_ptr<jobmanager::TimerQueue> _timers;
    std::unique_ptr<jobmanager::JobManager> _jobManager;
    std::unique_ptr<jobmanager::JobQueue> _jobQueue;
    std::unique_ptr<RtxRecordingTransport> _transport;

    std::unique_ptr<memory::PacketPoolAllocator> _allocator;
    std::unique_ptr<bridge::SsrcOutboundContext> _mainOutboundContext;
    std::unique_ptr<bridge::SsrcOutboundContext> _rtxOutboundContext;
    std::unique_ptr<bridge::PacketCache> _packetCache;
};

TEST_F(VideoNackReceiveJobTest, nacksNotAlreadyRespondedToAreHandled)
{
    uint16_t pid = 1;
    uint16_t blp = 3;
    uint64_t timestamp = 1000;
    const uint64_t rtt = 100 * utils::Time::ms;

    auto videoNackReceiveJob = std::make_unique<bridge::VideoNackReceiveJob>(*_rtxOutboundContext,
        *_transport,
        *_mainOutboundContext,
        pid,
        blp,
        timestamp,
        rtt);
    videoNackReceiveJob->run();

    EXPECT_EQ(timestamp, _rtxOutboundContext->lastRespondedNackTimestamp);
    EXPECT_EQ(pid, _rtxOutboundContext->lastRespondedNackPid);
    EXPECT_EQ(blp, _rtxOutboundContext->lastRespondedNackBlp);

    pid = 5;
    blp = 7;
    timestamp = 1001;

    videoNackReceiveJob = std::make_unique<bridge::VideoNackReceiveJob>(*_rtxOutboundContext,
        *_transport,
        *_mainOutboundContext,
        pid,
        blp,
        timestamp,
        rtt);
    videoNackReceiveJob->run();

    EXPECT_EQ(timestamp, _rtxOutboundContext->lastRespondedNackTimestamp);
    EXPECT_EQ(pid, _rtxOutboundContext->lastRespondedNackPid);
    EXPECT_EQ(blp, _rtxOutboundContext->lastRespondedNackBlp);
}

TEST_F(VideoNackReceiveJobTest, nacksAlreadyRespondedToWithinRttAreIgnored)
{
    const uint16_t pid = 1;
    const uint16_t blp = 3;
    const uint64_t timestamp = 1000;
    const uint64_t rtt = 100 * utils::Time::ms;

    auto videoNackReceiveJob = std::make_unique<bridge::VideoNackReceiveJob>(*_rtxOutboundContext,
        *_transport,
        *_mainOutboundContext,
        pid,
        blp,
        timestamp,
        rtt);
    videoNackReceiveJob->run();

    videoNackReceiveJob = std::make_unique<bridge::VideoNackReceiveJob>(*_rtxOutboundContext,
        *_transport,
        *_mainOutboundContext,
        pid,
        blp,
        timestamp + rtt - utils::Time::ms,
        rtt);
    videoNackReceiveJob->run();

    EXPECT_EQ(timestamp, _rtxOutboundContext->lastRespondedNackTimestamp);
}

TEST_F(VideoNackReceiveJobTest, nacksAlreadyRespondedToOutsideRttAreHandled)
{
    const uint16_t pid = 1;
    const uint16_t blp = 3;
    uint64_t timestamp = 1000;
    const uint64_t rtt = 100 * utils::Time::ms;

    auto videoNackReceiveJob = std::make_unique<bridge::VideoNackReceiveJob>(*_rtxOutboundContext,
        *_transport,
        *_mainOutboundContext,
        pid,
        blp,
        timestamp,
        rtt);
    videoNackReceiveJob->run();

    timestamp += rtt + utils::Time::ms;

    videoNackReceiveJob = std::make_unique<bridge::VideoNackReceiveJob>(*_rtxOutboundContext,
        *_transport,
        *_mainOutboundContext,
        pid,
        blp,
        timestamp,
        rtt);
    videoNackReceiveJob->run();

    EXPECT_EQ(timestamp, _rtxOutboundContext->lastRespondedNackTimestamp);
}

TEST_F(VideoNackReceiveJobTest, packetsInUpperHalfOfSequenceNumberRangeAreRetransmitted)
{
    forwardVideoPacket(39990, true);
    forwardVideoPackets(39991, 40000);

    EXPECT_EQ(std::vector<uint16_t>({40000}), nack(40000, 0));
    EXPECT_EQ(std::vector<uint16_t>({39990, 39991, 39993}), nack(39990, 0x5));
}

TEST_F(VideoNackReceiveJobTest, packetsBeforeLastKeyFrameAreNotRetransmitted)
{
    forwardVideoPacket(1000, true);
    forwardVideoPackets(1001, 1009);
    forwardVideoPacket(1010, true);
    forwardVideoPackets(1011, 1012);

    EXPECT_TRUE(nack(1000, 0x1FF).empty());
    EXPECT_EQ(std::vector<uint16_t>({1010, 1011}), nack(1009, 0x3));
}

TEST_F(VideoNackReceiveJobTest, packetsAreRetransmittedAcrossSequenceNumberRollover)
{
    forwardVideoPacket(65525, true);
    forwardVideoPackets(65526, 65529);
    forwardVideoPacket(65530, true);
    forwardVideoPackets(65531, 65540);

    // key frame and requested packet are on different sides of the rollover
    EXPECT_EQ(std::vector<uint16_t>({65535, 0, 1}), nack(65535, 0x3));
    EXPECT_EQ(std::vector<uint16_t>({4}), nack(4, 0));

    // packets before the key frame are still ignored when the last sent packet is after the rollover
    EXPECT_TRUE(nack(65525, 0xF).empty());
}

TEST_F(VideoNackReceiveJobTest, packetsAreRetransmittedLongAfterLastKeyFrame)
{
    forwardVideoPacket(1000, true);

    // more than half and more than a full 16-bit sequence number cycle after the key frame
    uint32_t next = 1001;
    for (const uint32_t requested : {33000u, 34000u, 60000u, 67000u, 100000u})
    {
        // advance in steps that are small enough to not trigger sequence number offset adjustment
        for (; next < requested; next += 400)
        {
            forwardVideoPacket(next, false);
        }
        forwardVideoPacket(requested, false);
        next = requested + 1;

        const uint16_t sequenceNumber = requested & 0xFFFFu;
        EXPECT_EQ(std::vector<uint16_t>({sequenceNumber}), nack(sequenceNumber, 0));
    }
}

TEST_F(VideoNackReceiveJobTest, h264PacketsAreRetransmittedInFullSequenceNumberRange)
{
    _mainOutboundContext = std::make_unique<bridge::SsrcOutboundContext>(mediaSsrc, *_allocator, h264RtpMap);
    _mainOutboundContext->packetCache.set(_packetCache.get());

    forwardVideoPackets(32760, 32775);
    EXPECT_EQ(std::vector<uint16_t>({32767, 32768, 32769}), nack(32767, 0x3));
}
