#ifndef PAPERPLANE_RTP_SEQUENCE_H
#define PAPERPLANE_RTP_SEQUENCE_H

#include <cstdint>
#include <optional>

// Nonempty audio access units as delivered by UxPlay after its reorder/resend buffer.
struct RtpSequence {
    uint32_t packets = 0;
    uint32_t missing = 0;
    uint32_t resets = 0;

    void flush() {
        if (previous) ++resets;
        previous.reset();
    }

    void delivered(uint16_t sequence, uint16_t confirmedEmpty = 0) {
        ++packets;
        if (previous) {
            // RFC 3550 Appendix A.1 thresholds distinguish plausible progress
            // from old duplicates or an unannounced sequence discontinuity.
            const uint16_t delta = static_cast<uint16_t>(sequence - *previous - confirmedEmpty);
            if (delta == 0 || delta > 65536 - 100) return;
            if (delta < 3000) missing += delta - 1;
            else ++resets;
        }
        previous = sequence;
    }

private:
    std::optional<uint16_t> previous;
};

#endif
