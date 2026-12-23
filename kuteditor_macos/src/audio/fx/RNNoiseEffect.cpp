#include "RNNoiseEffect.h"
#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <rnnoise.h>
}

RNNoiseEffect::RNNoiseEffect(QObject *parent)
    : MasterEffect(parent)
{
    m_states[0] = nullptr;
    m_states[1] = nullptr;
}

RNNoiseEffect::~RNNoiseEffect()
{
    cleanupStates();
}

static constexpr int RNN_FRAME_SIZE = 480; // 10ms at 48kHz
// Capacidad reservada de las FIFOs para no reasignar en el hilo de audio
// (bloques de hasta ~16k frames).
static constexpr size_t RNN_FIFO_RESERVE = 16384 + 2 * RNN_FRAME_SIZE;

void RNNoiseEffect::primeBuffers(int ch, int sampleRate)
{
    m_fifoIn[ch].clear();
    m_fifoIn[ch].reserve(RNN_FIFO_RESERVE);
    // Un frame de ceros en la salida: tras cada bloque la FIFO de salida
    // contiene siempre >= las muestras pedidas (latencia = RNN_FRAME_SIZE).
    m_fifoOut[ch].reserve(RNN_FIFO_RESERVE);
    m_fifoOut[ch].assign(RNN_FRAME_SIZE, 0.0f);
    // La misma latencia expresada en muestras del sample rate del host.
    const int sr = sampleRate > 0 ? sampleRate : 48000;
    const size_t dryLen = std::max<size_t>(
        1, size_t(std::lround(double(RNN_FRAME_SIZE) * sr / 48000.0)));
    m_dryDelay[ch].assign(dryLen, 0.0f);
    m_dryPos[ch] = 0;
}

void RNNoiseEffect::initStates(int channels, int sampleRate)
{
    cleanupStates();
    m_lastChannels = std::clamp(channels, 1, 2);
    for (int i = 0; i < m_lastChannels; ++i) {
        m_states[i] = rnnoise_create(nullptr);
        primeBuffers(i, sampleRate);
    }
}

void RNNoiseEffect::cleanupStates()
{
    for (int i = 0; i < 2; ++i) {
        if (m_states[i]) {
            rnnoise_destroy(m_states[i]);
            m_states[i] = nullptr;
        }
        m_fifoIn[i].clear();
        m_fifoOut[i].clear();
        m_dryDelay[i].clear();
        m_dryPos[i] = 0;
    }
    m_lastChannels = 0;
}

void RNNoiseEffect::reset()
{
    for (int i = 0; i < m_lastChannels; ++i) {
        if (m_states[i]) {
            // Re-create state to clear internal RNN memory
            rnnoise_destroy(m_states[i]);
            m_states[i] = rnnoise_create(nullptr);
        }
        primeBuffers(i, m_lastSR);
    }
}

void RNNoiseEffect::process(float *buffer, int nFrames, int channels, int sampleRate)
{
    if (channels <= 0 || nFrames <= 0 || sampleRate <= 0) {
        return;
    }

    // Initialize or re-create states if channels change
    int useChannels = std::min(channels, 2);
    if (!m_states[0] || m_lastChannels != useChannels || m_lastSR != sampleRate) {
        m_lastSR = sampleRate;
        initStates(useChannels, sampleRate);
    }

    const int FRAME_SIZE = RNN_FRAME_SIZE;
    double ratio = 48000.0 / sampleRate;

    // Process each channel independently
    for (int ch = 0; ch < useChannels; ++ch) {
        // 1. Resample incoming block to 48000 Hz if needed, and push to input FIFO
        if (sampleRate == 48000) {
            for (int i = 0; i < nFrames; ++i) {
                m_fifoIn[ch].push_back(buffer[i * channels + ch]);
            }
        } else {
            int targetFrames = std::round(nFrames * ratio);
            for (int i = 0; i < targetFrames; ++i) {
                double srcPos = i / ratio;
                int idx1 = std::min(int(std::floor(srcPos)), nFrames - 1);
                int idx2 = std::min(idx1 + 1, nFrames - 1);
                float frac = srcPos - idx1;
                float s1 = buffer[idx1 * channels + ch];
                float s2 = buffer[idx2 * channels + ch];
                m_fifoIn[ch].push_back(s1 * (1.0f - frac) + s2 * frac);
            }
        }

        // 2. Process available 480-sample blocks in the input FIFO
        size_t consumed = 0;
        while (m_fifoIn[ch].size() - consumed >= (size_t)FRAME_SIZE) {
            float inFrame[FRAME_SIZE];
            float outFrame[FRAME_SIZE];

            // Scale to RNNoise range (short scaled to float)
            for (int i = 0; i < FRAME_SIZE; ++i) {
                inFrame[i] = m_fifoIn[ch][consumed + i] * 32768.0f;
            }
            consumed += FRAME_SIZE;

            rnnoise_process_frame(m_states[ch], outFrame, inFrame);

            // Scale back and push to output FIFO
            for (int i = 0; i < FRAME_SIZE; ++i) {
                m_fifoOut[ch].push_back(outFrame[i] / 32768.0f);
            }
        }
        if (consumed > 0)
            m_fifoIn[ch].erase(m_fifoIn[ch].begin(), m_fifoIn[ch].begin() + consumed);
    }

    // 3. Retrieve and write output from output FIFO
    int requiredSrcFrames = (sampleRate == 48000) ? nFrames : std::round(nFrames * ratio);

    // Con la FIFO de salida cebada (primeBuffers) esto no debería ocurrir;
    // salvaguarda: si faltan muestras, dejar el bloque intacto.
    for (int ch = 0; ch < useChannels; ++ch) {
        if (m_fifoOut[ch].size() < (size_t)std::max(requiredSrcFrames, 1) ||
            m_dryDelay[ch].empty()) {
            return;
        }
    }

    const float wetMix = m_reduction;
    const float dryMix = 1.0f - wetMix;

    for (int ch = 0; ch < useChannels; ++ch) {
        std::vector<float> &dly = m_dryDelay[ch];
        const size_t dlyLen = dly.size();
        size_t pos = m_dryPos[ch];
        if (sampleRate == 48000) {
            for (int i = 0; i < nFrames; ++i) {
                // Dry retrasado la misma latencia que el wet
                const float in = buffer[i * channels + ch];
                const float dry = dly[pos];
                dly[pos] = in;
                if (++pos == dlyLen) pos = 0;
                const float wet = m_fifoOut[ch][i];
                buffer[i * channels + ch] = dry * dryMix + wet * wetMix;
            }
            m_fifoOut[ch].erase(m_fifoOut[ch].begin(), m_fifoOut[ch].begin() + nFrames);
        } else {
            // Resample from 48000 Hz to original sample rate
            for (int i = 0; i < nFrames; ++i) {
                double srcPos = i * ratio;
                int idx1 = std::min(int(std::floor(srcPos)), requiredSrcFrames - 1);
                int idx2 = std::min(idx1 + 1, requiredSrcFrames - 1);
                float frac = srcPos - idx1;
                float w1 = m_fifoOut[ch][idx1];
                float w2 = m_fifoOut[ch][idx2];
                float wet = w1 * (1.0f - frac) + w2 * frac;
                const float in = buffer[i * channels + ch];
                const float dry = dly[pos];
                dly[pos] = in;
                if (++pos == dlyLen) pos = 0;
                buffer[i * channels + ch] = dry * dryMix + wet * wetMix;
            }
            m_fifoOut[ch].erase(m_fifoOut[ch].begin(), m_fifoOut[ch].begin() + requiredSrcFrames);
        }
        m_dryPos[ch] = pos;
    }
}
