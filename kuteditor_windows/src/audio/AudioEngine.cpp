#include "AudioEngine.h"
#include "ui/TrackModel.h"
#include "TrackFxChain.h"

#include "fx/MasterEffect.h"
#include "fx/CompressorEffect.h"
#include "fx/LimiterEffect.h"
#include "fx/HighPassFilter.h"
#include "fx/LowPassFilter.h"
#include "fx/NotchFilter.h"
#include "fx/NoiseGateEffect.h"
#include "fx/DeNoiserEffect.h"
#include "fx/DeEsserEffect.h"
#include "fx/ExpanderEffect.h"
#include "fx/AutoDuckEffect.h"
#include "fx/AutoGainEffect.h"
#include "fx/EqualizerEffect.h"
#include "fx/StereoWidener.h"
#include "fx/PhaseInvertEffect.h"
#include "fx/MonoMixerEffect.h"
#include "fx/TrimGainEffect.h"

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define KUT_HAVE_MXCSR 1
#endif
#include <thread>
#include <QDebug>
#include <QMutexLocker>
#include <cmath>
#include <cstring>
#include <chrono>

static qint64 steadyClockNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// max() lock-free sobre un float atómico (acumuladores de pico RT → GUI).
static inline void atomicMaxFloat(std::atomic<float> &a, float v)
{
    float cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

// Remuestreo lineal de un segmento estéreo interleaved `seg` (srcN frames)
// a nFrames de salida, empezando en la posición fraccionaria `phase` y
// avanzando `rate` frames de source por frame de salida.
static inline void resampleLinearStereo(float *dst, const float *seg, int srcN,
                                        int nFrames, double phase, float rate,
                                        float gL, float gR)
{
    for (int f = 0; f < nFrames; ++f) {
        const double srcPos = phase + double(f) * rate;
        const qint64 idx0 = qint64(srcPos);
        if (idx0 >= srcN - 1) break;
        const qint64 idx1 = idx0 + 1;
        const float frac = float(srcPos - double(idx0));
        const float l = seg[idx0 * 2 + 0] * (1.f - frac) + seg[idx1 * 2 + 0] * frac;
        const float r = seg[idx0 * 2 + 1] * (1.f - frac) + seg[idx1 * 2 + 1] * frac;
        dst[f * 2 + 0] = l * gL;
        dst[f * 2 + 1] = r * gR;
    }
}

AudioEngine::AudioEngine(QObject *parent)
    : QObject(parent)
{
    // Crear efectos (todos hijos de this → se destruyen automáticamente)
    m_trimGain       = new TrimGainEffect(this);
    m_phaseInvert    = new PhaseInvertEffect(this);
    m_highPassFilter = new HighPassFilter(this);
    m_lowPassFilter  = new LowPassFilter(this);
    m_notchFilter    = new NotchFilter(this);
    m_deNoiser       = new RNNoiseEffect(this);
    m_deepFilter     = new DeepFilterEffect(this);
    m_noiseGate      = new NoiseGateEffect(this);
    m_expander       = new ExpanderEffect(this);
    m_compressor     = new CompressorEffect(this);
    m_deEsser        = new DeEsserEffect(this);
    m_equalizer      = new EqualizerEffect(this);
    m_autoGain       = new AutoGainEffect(this);
    m_autoDuck       = new AutoDuckEffect(this);
    m_stereoWidener  = new StereoWidener(this);
    m_monoMixer      = new MonoMixerEffect(this);
    m_limiter        = new LimiterEffect(this);

    // Cadena en orden de procesamiento:
    // Trim → PhaseInvert → HPF → LPF → Notch → DeNoiser → NoiseGate →
    // Expander → Compresor → DeEsser → EQ → AutoGain → AutoDuck →
    // StereoWidener → MonoMixer → Limitador
    m_fxChain = {
        m_trimGain,
        m_phaseInvert,
        m_highPassFilter,
        m_lowPassFilter,
        m_notchFilter,
        m_deNoiser,
        m_deepFilter,
        m_noiseGate,
        m_expander,
        m_compressor,
        m_deEsser,
        m_equalizer,
        m_autoGain,
        m_autoDuck,
        m_stereoWidener,
        m_monoMixer,
        m_limiter
    };

    // Conectar señales de compatibilidad
    connect(m_limiter, &MasterEffect::changed, this, &AudioEngine::limiterChanged);
    connect(m_compressor, &MasterEffect::changed, this, &AudioEngine::compChanged);

    // Notificar a QML cuando cualquier efecto master se activa/desactiva
    for (auto *fx : m_fxChain) {
        connect(fx, &MasterEffect::changed, this, &AudioEngine::masterFxChanged);
    }

    m_uiTimer.setTimerType(Qt::PreciseTimer);
    m_uiTimer.setInterval(16); // ~60 fps
    connect(&m_uiTimer, &QTimer::timeout, this, &AudioEngine::onUpdateTimer);
}

AudioEngine::~AudioEngine()
{
    if (m_state != State::Stopped) {
        stop();
    }
}

// =========================================================================
//  Compatibilidad: delegaciones Limitador
// =========================================================================
bool AudioEngine::limiterEnabled() const { return m_limiter->enabled(); }
void AudioEngine::setLimiterEnabled(bool v) { m_limiter->setEnabled(v); }
float AudioEngine::limiterThresholdDb() const { return m_limiter->thresholdDb(); }
void AudioEngine::setLimiterThresholdDb(float v) { m_limiter->setThresholdDb(v); }
float AudioEngine::limiterGainReduction() const { return m_limiter->gainReduction(); }

// =========================================================================
//  Compatibilidad: delegaciones Compresor
// =========================================================================
bool AudioEngine::compEnabled() const { return m_compressor->enabled(); }
void AudioEngine::setCompEnabled(bool v) { m_compressor->setEnabled(v); }
float AudioEngine::compThresholdDb() const { return m_compressor->thresholdDb(); }
void AudioEngine::setCompThresholdDb(float v) { m_compressor->setThresholdDb(v); }
float AudioEngine::compRatio() const { return m_compressor->ratio(); }
void AudioEngine::setCompRatio(float v) { m_compressor->setRatio(v); }
float AudioEngine::compAttackMs() const { return m_compressor->attackMs(); }
void AudioEngine::setCompAttackMs(float v) { m_compressor->setAttackMs(v); }
float AudioEngine::compReleaseMs() const { return m_compressor->releaseMs(); }
void AudioEngine::setCompReleaseMs(float v) { m_compressor->setReleaseMs(v); }
float AudioEngine::compMakeupDb() const { return m_compressor->makeupDb(); }
void AudioEngine::setCompMakeupDb(float v) { m_compressor->setMakeupDb(v); }
float AudioEngine::compGainReduction() const { return m_compressor->gainReduction(); }

// =========================================================================
//  Velocidad de reproducción
// =========================================================================
void AudioEngine::setPlaybackRate(float rate)
{
    rate = std::clamp(rate, 0.5f, 3.0f);
    if (qFuzzyCompare(rate, m_playbackRate.load(std::memory_order_relaxed))) return;
    m_playbackRate.store(rate, std::memory_order_relaxed);
    emit playbackRateChanged();
}

// =========================================================================
//  TrackModel
// =========================================================================
void AudioEngine::setTrackModel(TrackModel *model)
{
    m_trackModel = model;
    if (m_trackModel) {
        auto sync = [this]() {
            const double newTotal = double(totalFrames()) / SAMPLE_RATE;
            if (std::abs(newTotal - m_totalTime) > 1e-6) {
                m_totalTime = newTotal;
                emit totalTimeChanged();
            }
        };
        connect(m_trackModel, &TrackModel::clipsChanged, this, [sync](int){ sync(); });
        connect(m_trackModel, &TrackModel::countChanged, this, sync);
        connect(m_trackModel, &QObject::destroyed, this, [this]() {
            m_trackModel = nullptr;
        });
    }
}

// =========================================================================
//  Transporte
// =========================================================================
void AudioEngine::play()
{
    if (m_state == State::Playing) return;
    if (m_state == State::Recording) return;
    if (m_exportInProgress) return;   // export usa las mismas instancias de FX
    if (!m_trackModel || m_trackModel->count() == 0) return;

    const int maxFrames = totalFrames();
    m_totalTime = double(maxFrames) / SAMPLE_RATE;
    emit totalTimeChanged();

    if (maxFrames <= 0) {
        qDebug() << "[AudioEngine] Nada que reproducir (pistas vacías)";
        return;
    }

    {
        qint64 currentHead = m_playheadFrame.load(std::memory_order_relaxed);
        if (currentHead >= maxFrames) {
            currentHead = 0;
            m_playheadFrame.store(0, std::memory_order_relaxed);
        }
        m_playStartFrame.store(currentHead, std::memory_order_relaxed);
        m_mixStartFrame.store(currentHead, std::memory_order_relaxed);
        m_mixEndFrame.store(currentHead, std::memory_order_relaxed);
        m_mixCallbackNs.store(steadyClockNs(), std::memory_order_relaxed);
    }

    // readMixSegment() lee directamente de los clips sin flatCache,
    // así que no necesitamos prepareForPlayback().

    // Resetear estado de todos los efectos al iniciar playback
    for (auto *fx : m_fxChain) fx->reset();
    // Resetear FX por pista
    for (int i = 0; i < m_trackModel->rowCount(); ++i) {
        TrackFxChain *fc = m_trackModel->trackFxChain(i);
        if (fc) fc->resetAll();
    }

    m_state = State::Playing;
    m_monitoring = false;
    m_uiTimer.start();
    qDebug() << "[AudioEngine] Play desde" << m_playheadFrame << "/" << maxFrames;
    emit stateChanged();
    emit playbackStarted();
}

void AudioEngine::record()
{
    if (m_state == State::Recording) return;
    if (m_exportInProgress) return;   // export usa las mismas instancias de FX
    if (m_state == State::Playing) stop();
    if (!m_trackModel) return;

    const QList<int> armed = m_trackModel->armedTrackIndices();
    if (armed.isEmpty()) {
        qWarning() << "[AudioEngine] No se puede grabar: ninguna pista armada.";
        return;
    }

    qint64 startFrame = m_playheadFrame.load(std::memory_order_relaxed);
    m_recordStartFrame = startFrame;
    m_samplesRecorded.store(0, std::memory_order_relaxed);

    // Un ring SPSC preasignado por pista armada (~21 s de estéreo a 48 kHz:
    // margen para que el hilo de volcado aguante crecimientos del buffer o
    // un GUI ocupado sin perder audio). Se crean (y se tocan sus páginas)
    // aquí, en el hilo GUI; el callback solo copia.
    constexpr std::size_t kRingFloats = std::size_t(1) << 21;
    auto session = std::make_unique<RecSession>();
    session->startFrame = startFrame;
    for (int idx : armed)
        session->rings.push_back(std::make_unique<RecordRing>(idx, CHANNELS, kRingFloats));

    for (int idx : armed) {
        m_trackModel->beginRecording(idx, startFrame, SAMPLE_RATE, CHANNELS);
    }

    RecSession *s = session.get();
    m_recSessionOwner = std::move(session);
    m_recDrainThread = std::thread([this, s]() { recDrainLoop(s); });
    m_recSession.store(s, std::memory_order_seq_cst);

    m_state = State::Recording;
    m_monitoring = false;
    m_uiTimer.start();

    qDebug() << "[AudioEngine] Record START en" << armed.size()
             << "pistas:" << armed << "desde frame" << startFrame
             << "(" << double(startFrame) / SAMPLE_RATE << "s )";
    emit stateChanged();
    emit recordingStarted();
}

void AudioEngine::stop()
{
    if (m_state == State::Stopped) return;

    const State prev = m_state;
    m_state = State::Stopped;
    m_monitoring = false;
    m_uiTimer.stop();

    if (prev == State::Recording) {
        int maxFramesRec = 0;
        const qint64 startFrameRec = m_recordStartFrame;
        qint64 droppedFrames = 0, droppedBlocks = 0;
        if (m_recSessionOwner) {
            for (const auto &r : m_recSessionOwner->rings) {
                maxFramesRec = std::max(maxFramesRec,
                    int(r->framesDelivered.load(std::memory_order_relaxed)));
            }
        }

        // Vacía los rings por completo (sin perder la cola) antes de cerrar
        // las tomas.
        stopRecordingPipeline();
        if (m_recSessionOwner) {
            for (const auto &r : m_recSessionOwner->rings) {
                maxFramesRec = std::max(maxFramesRec,
                    int(r->framesDelivered.load(std::memory_order_relaxed)));
                droppedFrames += r->droppedFrames.load(std::memory_order_relaxed);
                droppedBlocks += r->droppedBlocks.load(std::memory_order_relaxed);
            }
        }

        if (m_trackModel) {
            for (int i = 0; i < m_trackModel->rowCount(); ++i) {
                m_trackModel->finishRecording(i);
            }
            const int maxFrames = totalFrames();
            m_totalTime = double(maxFrames) / SAMPLE_RATE;
            emit totalTimeChanged();
        }
        m_recSessionOwner.reset();

        if (droppedFrames > 0) {
            qWarning() << "[AudioEngine] Grabación: se descartaron" << droppedFrames
                       << "frames en" << droppedBlocks
                       << "bloques por desbordamiento del ring de entrada"
                       << "(rellenados con silencio para mantener la sincronía)";
        }

        const qint64 finalFrame = startFrameRec + maxFramesRec;
        m_playheadFrame.store(finalFrame, std::memory_order_relaxed);
        m_currentTime = double(finalFrame) / SAMPLE_RATE;
        emit timeChanged();

        qDebug() << "[AudioEngine] Record STOP: máximo" << maxFramesRec << "frames esta toma";
        emit recordingStopped(maxFramesRec);
    } else if (prev == State::Playing) {
        qDebug() << "[AudioEngine] Stop playback en frame" << m_playheadFrame;
        if (m_returnPlayheadOnStop) {
            const qint64 startF = m_playStartFrame.load(std::memory_order_relaxed);
            m_playheadFrame.store(startF, std::memory_order_relaxed);
            m_currentTime = double(startF) / SAMPLE_RATE;
            emit timeChanged();
        }
        emit playbackStopped();
    }

    m_masterLeftLevel = 0.0f;
    m_masterRightLevel = 0.0f;
    m_peakAccumL.store(0.0f, std::memory_order_relaxed);
    m_peakAccumR.store(0.0f, std::memory_order_relaxed);
    m_peakAccumValid.store(false, std::memory_order_relaxed);
    if (m_trackModel) {
        for (int i = 0; i < m_trackModel->rowCount(); ++i) {
            m_trackModel->updateTrackLevel(i, 0.0f, 0.0f);
        }
        emit m_trackModel->trackLevelsChanged();
        m_trackModel->freeFlatCaches();
    }
    emit levelsChanged();
    emit stateChanged();

    checkMonitoring();
}

void AudioEngine::checkMonitoring()
{
    if (m_state != State::Stopped) return;

    bool hasArmed = false;
    if (m_trackModel) {
        const auto armed = m_trackModel->armedTrackIndices();
        hasArmed = !armed.isEmpty();
    }

    if (hasArmed && !m_monitoring) {
        m_monitoring = true;
        m_uiTimer.start();
    } else if (!hasArmed && m_monitoring) {
        m_monitoring = false;
        m_uiTimer.stop();
        if (m_trackModel) {
            for (int i = 0; i < m_trackModel->rowCount(); ++i)
                m_trackModel->updateTrackLevel(i, 0.0f, 0.0f);
            emit m_trackModel->trackLevelsChanged();
        }
    }
}

void AudioEngine::seekTime(double seconds)
{
    if (m_trackModel) {
        const qint64 tf = totalFrames();
        const double newTotal = double(tf) / SAMPLE_RATE;
        if (std::abs(newTotal - m_totalTime) > 1e-6) {
            m_totalTime = newTotal;
            emit totalTimeChanged();
        }
    }

    const double clamped = std::max(0.0, seconds);
    const qint64 newFrame = static_cast<qint64>(clamped * SAMPLE_RATE);
    m_playheadFrame.store(newFrame, std::memory_order_relaxed);
    m_mixStartFrame.store(newFrame, std::memory_order_relaxed);
    m_mixEndFrame.store(newFrame, std::memory_order_relaxed);
    m_mixCallbackNs.store(steadyClockNs(), std::memory_order_relaxed);
    m_currentTime = clamped;
    emit timeChanged();
}

void AudioEngine::setLoopRegion(double startSec, double endSec)
{
    if (startSec < 0 || endSec < 0 || endSec <= startSec) {
        m_loopStartFrame.store(-1, std::memory_order_relaxed);
        m_loopEndFrame.store(-1, std::memory_order_relaxed);
    } else {
        m_loopStartFrame.store(qint64(startSec * SAMPLE_RATE), std::memory_order_relaxed);
        m_loopEndFrame.store(qint64(endSec * SAMPLE_RATE), std::memory_order_relaxed);
    }
}

// =========================================================================
//  Audio input (grabación)
// =========================================================================
// Flush-to-zero + denormals-are-zero en el hilo de audio: biquads y
// seguidores de envolvente decaen a subnormales tras silencios y disparan
// la CPU (x86). MXCSR es por hilo; ponerlo en cada callback es barato.
// En ARM (aarch64) no se toca.
static inline void enableDenormalFlush()
{
#ifdef KUT_HAVE_MXCSR
    _mm_setcsr(_mm_getcsr() | 0x8040u);   // FTZ (bit 15) | DAZ (bit 6)
#endif
}

void AudioEngine::onAudioInput(int trackIndex, const float *interleaved, int nFrames)
{
    if (!interleaved || nFrames <= 0 || !m_trackModel) return;
    enableDenormalFlush();

    float peakL = 0.0f, peakR = 0.0f;
    float sumL = 0.0f, sumR = 0.0f;
    for (int i = 0; i < nFrames; ++i) {
        const float l = interleaved[i * 2 + 0];
        const float r = interleaved[i * 2 + 1];
        const float al = std::abs(l);
        const float ar = std::abs(r);
        if (al > peakL) peakL = al;
        if (ar > peakR) peakR = ar;
        sumL += l * l;
        sumR += r * r;
    }

    // VU de la pista: necesita m_tracks, protegido por el mutex del modelo
    // (que el GUI y el hilo de volcado pueden tener). Nunca bloquear aquí:
    // tryLock una vez; si está ocupado se omite la medición de este bloque
    // (la grabación de abajo no depende del lock).
    TrackModel *tm = m_trackModel;
    QRecursiveMutex &tmx = tm->audioMutex();
    if (tmx.tryLock()) {
        // mixerSnapshot no asigna memoria (getTrackData construía un QVariantMap
        // en cada callback).
        const float gainTrack = tm->mixerSnapshot(trackIndex).gain;
        peakL = std::min(1.0f, peakL * gainTrack);
        peakR = std::min(1.0f, peakR * gainTrack);

        const float prevL = tm->getTrackLevelLeft(trackIndex);
        const float prevR = tm->getTrackLevelRight(trackIndex);
        const float smoothedL = (peakL > prevL) ? peakL : (prevL * 0.85f + peakL * 0.15f);
        const float smoothedR = (peakR > prevR) ? peakR : (prevR * 0.85f + peakR * 0.15f);
        tm->updateTrackLevel(trackIndex, smoothedL, smoothedR);
        tmx.unlock();
    } else {
        peakL = std::min(1.0f, peakL);
        peakR = std::min(1.0f, peakR);
    }

    if (m_state.load(std::memory_order_acquire) != State::Recording) return;

    atomicMaxFloat(m_peakAccumL, peakL);
    atomicMaxFloat(m_peakAccumR, peakR);
    m_peakAccumValid.store(true, std::memory_order_relaxed);

    // Sin locks, sin asignaciones, sin señales: copiar el bloque al ring de
    // la pista. El hilo de volcado lo escribe en la toma (writeSamplesAt).
    struct RtUser {
        std::atomic<int> &n;
        explicit RtUser(std::atomic<int> &c) : n(c) { n.fetch_add(1, std::memory_order_seq_cst); }
        ~RtUser() { n.fetch_sub(1, std::memory_order_seq_cst); }
    } rtUser(m_recRtUsers);
    RecSession *session = m_recSession.load(std::memory_order_seq_cst);
    if (!session) return;
    RecordRing *ring = session->ringFor(trackIndex);
    if (!ring) return;

    // framesDelivered solo lo incrementa este productor (una pista = un
    // dispositivo = un hilo de callback).
    const qint64 framesAlready = ring->framesDelivered.load(std::memory_order_relaxed);
    const qint64 startFrame = session->startFrame + framesAlready;
    if (!ring->push(startFrame, interleaved, nFrames)) {
        // Ring lleno: se descarta el bloque (el consumidor rellenará el hueco
        // con silencio al llegar el siguiente, conservando la sincronía).
        ring->droppedFrames.fetch_add(nFrames, std::memory_order_relaxed);
        ring->droppedBlocks.fetch_add(1, std::memory_order_relaxed);
        ring->lastBlockDropped.store(true, std::memory_order_relaxed);
    } else {
        ring->lastBlockDropped.store(false, std::memory_order_relaxed);
    }
    const qint64 totalNow = framesAlready + nFrames;
    ring->framesDelivered.store(totalNow, std::memory_order_relaxed);

    qint64 prevMax = m_samplesRecorded.load(std::memory_order_relaxed);
    while (totalNow > prevMax && !m_samplesRecorded.compare_exchange_weak(prevMax, totalNow, std::memory_order_relaxed)) {
        // Loop until updated or another thread set it higher
    }

    const qint64 newHead = startFrame + nFrames;
    qint64 current = m_playheadFrame.load(std::memory_order_relaxed);
    while (newHead > current && !m_playheadFrame.compare_exchange_weak(current, newHead, std::memory_order_relaxed)) {
        // Loop until updated or another thread set it higher
    }
}

// =========================================================================
//  Hilo de volcado de la grabación (consumidor de los RecordRing)
// =========================================================================
void AudioEngine::recDrainLoop(RecSession *s)
{
    std::vector<float> scratch;
    // Bloques coalescidos de hasta ~0.5 s por llamada a writeSamplesAt.
    scratch.reserve(std::size_t(SAMPLE_RATE / 2 + 8192) * CHANNELS);
    while (true) {
        bool stopping;
        {
            std::unique_lock<std::mutex> lk(s->cvMutex);
            s->cv.wait_for(lk, std::chrono::milliseconds(10),
                           [s]() { return s->stopRequested; });
            stopping = s->stopRequested;
        }
        // stopRequested solo se activa cuando ya ningún callback puede
        // escribir en los rings: este último vaciado no pierde la cola.
        drainRecSession(s, scratch);
        if (stopping) {
            // Consolidar las tomas (recorta la reserva sobrante; la copia se
            // hace aquí, fuera del hilo GUI y del mutex del modelo) antes de
            // que finishRecording construya el mipmap definitivo.
            if (TrackModel *tm = m_trackModel) {
                for (const auto &r : s->rings) {
                    // Si se descartaron bloques al final (overflow), completar
                    // con silencio hasta lo entregado por el dispositivo: todas
                    // las pistas de la toma terminan en el mismo frame.
                    if (r->lastBlockDropped.load(std::memory_order_relaxed)) {
                        const qint64 endFrame = s->startFrame +
                            r->framesDelivered.load(std::memory_order_relaxed);
                        const float zeros[CHANNELS] = {};
                        if (endFrame > s->startFrame)
                            tm->writeSamplesAt(r->trackIndex(), endFrame - 1, zeros, 1,
                                               SAMPLE_RATE, r->channels());
                    }
                    tm->compactRecording(r->trackIndex());
                }
            }
            break;
        }
    }
}

void AudioEngine::drainRecSession(RecSession *s, std::vector<float> &scratch)
{
    TrackModel *tm = m_trackModel;
    if (!tm) return;
    const std::size_t maxCoalesceFrames = SAMPLE_RATE / 2;

    for (const auto &ringPtr : s->rings) {
        RecordRing &ring = *ringPtr;
        const int ch = ring.channels();
        qint64 accStart = 0;
        std::size_t accFrames = 0;

        auto flush = [&]() {
            if (accFrames == 0) return;
            tm->writeSamplesAt(ring.trackIndex(), accStart, scratch.data(),
                               int(accFrames), SAMPLE_RATE, ch);
            accFrames = 0;
        };

        std::int64_t blkStart = 0;
        int blkFrames = 0;
        while (ring.peekHeader(blkStart, blkFrames)) {
            if (blkFrames <= 0) {            // no debería ocurrir
                ring.popBlock(nullptr, 0);
                continue;
            }
            // Solo se unen bloques contiguos en la línea de tiempo; un hueco
            // (overflow) se pasa tal cual a writeSamplesAt, que lo rellena.
            if (accFrames > 0 &&
                (blkStart != accStart + qint64(accFrames) ||
                 accFrames + std::size_t(blkFrames) > maxCoalesceFrames)) {
                flush();
            }
            if (accFrames == 0) accStart = blkStart;
            const std::size_t needFloats = (accFrames + std::size_t(blkFrames)) * std::size_t(ch);
            if (scratch.size() < needFloats) scratch.resize(needFloats);   // fuera del hilo RT
            ring.popBlock(scratch.data() + accFrames * std::size_t(ch), blkFrames);
            accFrames += std::size_t(blkFrames);
        }
        flush();
    }
}

void AudioEngine::stopRecordingPipeline()
{
    // 1) Retirar la sesión del hilo RT y esperar a que ningún callback la use
    //    (seq_cst con el fetch_add/load de onAudioInput: o el callback ve
    //    nullptr, o aquí vemos su contador > 0).
    m_recSession.store(nullptr, std::memory_order_seq_cst);
    while (m_recRtUsers.load(std::memory_order_seq_cst) != 0)
        std::this_thread::yield();

    // 2) Parar el hilo de volcado tras un vaciado completo de los rings.
    if (m_recSessionOwner) {
        RecSession *s = m_recSessionOwner.get();
        {
            std::lock_guard<std::mutex> lk(s->cvMutex);
            s->stopRequested = true;
        }
        s->cv.notify_all();
    }
    if (m_recDrainThread.joinable())
        m_recDrainThread.join();
}

// =========================================================================
//  Helper: lee samples del source con interpolación lineal para rate != 1.0
//  Escribe `outFrames` frames estéreo en `dst`. Lee desde `src` empezando
//  en `srcStart`, consumiendo `outFrames * rate` frames del source.
// =========================================================================
static void readResampled(float *dst, const float *src,
                          qint64 srcStart, qint64 srcTotalFrames,
                          int srcChannels, int outFrames,
                          float rate, float gainL, float gainR, float gain)
{
    if (qFuzzyCompare(rate, 1.0f)) {
        // Fast path: copia directa sin interpolación
        const qint64 avail = std::min<qint64>(outFrames, srcTotalFrames - srcStart);
        if (srcChannels == 2) {
            const float *s = src + srcStart * 2;
            for (qint64 f = 0; f < avail; ++f) {
                dst[f * 2 + 0] = s[f * 2 + 0] * gain * gainL;
                dst[f * 2 + 1] = s[f * 2 + 1] * gain * gainR;
            }
        } else {
            const float *s = src + srcStart * srcChannels;
            for (qint64 f = 0; f < avail; ++f) {
                const float v = s[f * srcChannels] * gain;
                dst[f * 2 + 0] = v * gainL;
                dst[f * 2 + 1] = v * gainR;
            }
        }
        return;
    }

    // Interpolated path
    for (int f = 0; f < outFrames; ++f) {
        const double srcPos = srcStart + double(f) * rate;
        const qint64 idx0 = qint64(srcPos);
        if (idx0 >= srcTotalFrames) break;
        const qint64 idx1 = std::min(idx0 + 1, srcTotalFrames - 1);
        const float frac = float(srcPos - idx0);

        if (srcChannels == 2) {
            const float l = src[idx0 * 2 + 0] * (1.f - frac) + src[idx1 * 2 + 0] * frac;
            const float r = src[idx0 * 2 + 1] * (1.f - frac) + src[idx1 * 2 + 1] * frac;
            dst[f * 2 + 0] = l * gain * gainL;
            dst[f * 2 + 1] = r * gain * gainR;
        } else {
            const float v0 = src[idx0 * srcChannels];
            const float v1 = src[idx1 * srcChannels];
            const float v = (v0 * (1.f - frac) + v1 * frac) * gain;
            dst[f * 2 + 0] = v * gainL;
            dst[f * 2 + 1] = v * gainR;
        }
    }
}

// Versión sin gain/pan (para sidechains)
static void readResampledRaw(float *dst, const float *src,
                             qint64 srcStart, qint64 srcTotalFrames,
                             int srcChannels, int outFrames, float rate)
{
    if (qFuzzyCompare(rate, 1.0f)) {
        const qint64 avail = std::min<qint64>(outFrames, srcTotalFrames - srcStart);
        if (srcChannels == 2) {
            const float *s = src + srcStart * 2;
            for (qint64 f = 0; f < avail; ++f) {
                dst[f * 2 + 0] = s[f * 2 + 0];
                dst[f * 2 + 1] = s[f * 2 + 1];
            }
        } else {
            const float *s = src + srcStart * srcChannels;
            for (qint64 f = 0; f < avail; ++f) {
                dst[f * 2 + 0] = s[f * srcChannels];
                dst[f * 2 + 1] = s[f * srcChannels];
            }
        }
        return;
    }

    for (int f = 0; f < outFrames; ++f) {
        const double srcPos = srcStart + double(f) * rate;
        const qint64 idx0 = qint64(srcPos);
        if (idx0 >= srcTotalFrames) break;
        const qint64 idx1 = std::min(idx0 + 1, srcTotalFrames - 1);
        const float frac = float(srcPos - idx0);

        if (srcChannels == 2) {
            dst[f * 2 + 0] = src[idx0 * 2 + 0] * (1.f - frac) + src[idx1 * 2 + 0] * frac;
            dst[f * 2 + 1] = src[idx0 * 2 + 1] * (1.f - frac) + src[idx1 * 2 + 1] * frac;
        } else {
            const float v = src[idx0 * srcChannels] * (1.f - frac) + src[idx1 * srcChannels] * frac;
            dst[f * 2 + 0] = v;
            dst[f * 2 + 1] = v;
        }
    }
}

// =========================================================================
//  Playback mix
// =========================================================================
void AudioEngine::playbackMix(float *out, int nFrames)
{
    if (!out || nFrames <= 0) return;

    std::memset(out, 0, sizeof(float) * nFrames * CHANNELS);

    const State state = m_state.load(std::memory_order_acquire);
    if ((state != State::Playing && state != State::Recording) || !m_trackModel) return;
    enableDenormalFlush();

    // El hilo GUI modifica m_tracks (añadir/quitar/mover pistas) bajo este
    // mutex. Tomarlo una vez para todo el bloque (es recursivo: los helpers
    // de TrackModel que lo vuelven a tomar no bloquean). Nunca bloquear el
    // hilo de audio: reintentar tryLock un tiempo acotado (contención breve,
    // p. ej. lecturas de QML) y si el GUI sigue ocupado, emitir silencio en
    // este bloque.
    QRecursiveMutex &tmx = m_trackModel->audioMutex();
    bool tmLocked = tmx.tryLock();
    if (!tmLocked) {
        const qint64 budgetNs = std::min<qint64>(
            500000, qint64(double(nFrames) / SAMPLE_RATE * 0.25e9));
        const qint64 t0 = steadyClockNs();
        while (!(tmLocked = tmx.tryLock()) && steadyClockNs() - t0 < budgetNs)
            std::this_thread::yield();
        if (!tmLocked) return;   // silencio (out ya está a cero)
    }
    struct TmUnlock { QRecursiveMutex &m; ~TmUnlock() { m.unlock(); } } tmUnlock{tmx};

    const int trackCount = m_trackModel->rowCount();
    if (trackCount == 0) return;

    const bool anySolo = m_trackModel->anyTrackInSolo();

    qint64 startFrame = m_playheadFrame.load(std::memory_order_relaxed);

    const float rate = m_playbackRate.load(std::memory_order_relaxed);
    const bool unityRate = qFuzzyCompare(rate, 1.0f);
    // Fase fraccionaria arrastrada desde el bloque anterior. Si el playhead
    // no es el que dejamos (seek/play/loop desde el GUI) o rate == 1, se
    // reinicia: así el remuestreo es continuo entre bloques (sin el salto
    // de fase por bloque que causaba ceil()).
    if (unityRate || startFrame != m_rtPhaseHead)
        m_rtSrcPhase = 0.0;
    const double srcPhase = m_rtSrcPhase;
    // Posición exacta (relativa a startFrame) al final del bloque
    const double exactAdvance = unityRate ? double(nFrames)
                                          : srcPhase + double(nFrames) * rate;
    // Frames enteros que avanza el playhead; el resto queda como fase
    const qint64 sourceAdvance = qint64(std::floor(exactAdvance));
    // Frames de source a leer para interpolar todo el bloque (+2 de margen)
    const int srcFramesNeeded = int(std::ceil(exactAdvance)) + 2;
    qint64 maxFrameSeen = 0;

    for (int t = 0; t < trackCount; ++t) {
        const auto snap = m_trackModel->mixerSnapshot(t);
        if (!snap.valid) continue;
        if (snap.muted) {
            m_trackModel->updateTrackLevel(t, 0.0f, 0.0f);
            continue;
        }
        if (state == State::Recording && snap.armed) {
            continue;
        }
        if (anySolo && !snap.solo) {
            m_trackModel->updateTrackLevel(t, 0.0f, 0.0f);
            continue;
        }
        const float gain = snap.gain;

        const float panVal = m_trackModel->getTrackPan(t);
        const float gainR = std::min(1.0f, 1.0f + panVal);
        const float gainL = std::min(1.0f, 1.0f - panVal);

        // Verificar que la pista tiene audio y no hemos pasado el final
        const qint64 trackFrames = m_trackModel->trackFrameCount(t);
        if (trackFrames <= 0) {
            m_trackModel->updateTrackLevel(t, 0.0f, 0.0f);
            continue;
        }
        if (trackFrames > maxFrameSeen) maxFrameSeen = trackFrames;
        if (startFrame >= trackFrames) {
            m_trackModel->updateTrackLevel(t, 0.0f, 0.0f);
            continue;
        }

        // --- Buffer temporal para esta pista (estéreo) ---
        thread_local QVector<float> trackBuf;
        if (trackBuf.size() < nFrames * 2)
            trackBuf.resize(nFrames * 2);
        std::memset(trackBuf.data(), 0, sizeof(float) * nFrames * 2);

        if (unityRate) {
            // Fast path: rate == 1.0, lectura directa sin interpolación
            // readMixSegment aplica fades, gain de clip, envelope y denoiser
            thread_local QVector<float> segBuf;
            if (segBuf.size() < nFrames * 2)
                segBuf.resize(nFrames * 2);

            m_trackModel->readMixSegment(t, startFrame, nFrames, segBuf.data());

            // Aplicar gain de pista y pan
            for (int f = 0; f < nFrames; ++f) {
                trackBuf[f * 2 + 0] = segBuf[f * 2 + 0] * gain * gainL;
                trackBuf[f * 2 + 1] = segBuf[f * 2 + 1] * gain * gainR;
            }
        } else {
            // Slow path: rate != 1.0, leer srcFramesNeeded frames y resamplear
            // con interpolación lineal desde la fase arrastrada
            thread_local QVector<float> segBuf;
            if (segBuf.size() < srcFramesNeeded * 2)
                segBuf.resize(srcFramesNeeded * 2);

            m_trackModel->readMixSegment(t, startFrame, srcFramesNeeded, segBuf.data());
            resampleLinearStereo(trackBuf.data(), segBuf.constData(), srcFramesNeeded,
                                 nFrames, srcPhase, rate, gain * gainL, gain * gainR);
        }

        // --- Aplicar cadena FX de la pista ---
        // trackFxChainIfExists: nunca crea QObjects en el hilo de audio.
        TrackFxChain *fxc = m_trackModel->trackFxChainIfExists(t);
        if (fxc && fxc->hasActiveEffects()) {
            AutoDuckEffect *ad = fxc->autoDuck();
            if (ad && ad->enabled()) {
                const int ctrlIdx = ad->controlTrack();
                if (ctrlIdx >= 0 && ctrlIdx != t) {
                    const auto ctrlSnap = m_trackModel->mixerSnapshot(ctrlIdx);
                    const bool ctrlSilenced = !ctrlSnap.valid || ctrlSnap.muted ||
                                              (anySolo && !ctrlSnap.solo);
                    if (ctrlSilenced) {
                        ad->reset();
                    } else {
                        const qint64 ctrlFrames = m_trackModel->trackFrameCount(ctrlIdx);

                        if (ctrlFrames > 0 && startFrame < ctrlFrames) {
                            thread_local QVector<float> trackScBuf;
                            if (trackScBuf.size() < nFrames * 2) trackScBuf.resize(nFrames * 2);
                            std::memset(trackScBuf.data(), 0, sizeof(float) * nFrames * 2);

                            if (unityRate) {
                                m_trackModel->readMixSegment(ctrlIdx, startFrame, nFrames, trackScBuf.data());
                            } else {
                                const int srcN = srcFramesNeeded;
                                thread_local QVector<float> scSeg;
                                if (scSeg.size() < srcN * 2) scSeg.resize(srcN * 2);
                                m_trackModel->readMixSegment(ctrlIdx, startFrame, srcN, scSeg.data());
                                resampleLinearStereo(trackScBuf.data(), scSeg.constData(), srcN,
                                                     nFrames, srcPhase, rate, 1.0f, 1.0f);
                            }
                            ad->feedSidechain(trackScBuf.data(), nFrames, 2, SAMPLE_RATE);
                        } else {
                            ad->reset();
                        }
                    }
                } else {
                    ad->reset();
                }
            }

            fxc->process(trackBuf.data(), nFrames, 2, SAMPLE_RATE);

            // AutoDuck::process() es un no-op: la atenuación real la aplica
            // processDuck() (igual que en ExportManager::mixDown).
            if (ad && ad->enabled())
                ad->processDuck(trackBuf.data(), nFrames, 2, SAMPLE_RATE);
        }

        // --- Sumar al bus master y medir niveles ---
        float peakTL = 0.0f, peakTR = 0.0f;
        for (int f = 0; f < nFrames; ++f) {
            const float lv = trackBuf[f * 2 + 0];
            const float rv = trackBuf[f * 2 + 1];
            out[f * 2 + 0] += lv;
            out[f * 2 + 1] += rv;
            const float al = std::abs(lv);
            const float ar = std::abs(rv);
            if (al > peakTL) peakTL = al;
            if (ar > peakTR) peakTR = ar;
        }

        const float prevL = m_trackModel->getTrackLevelLeft(t);
        const float prevR = m_trackModel->getTrackLevelRight(t);
        const float smoothedL = (peakTL > prevL) ? peakTL : (prevL * 0.85f + peakTL * 0.15f);
        const float smoothedR = (peakTR > prevR) ? peakTR : (prevR * 0.85f + peakTR * 0.15f);
        m_trackModel->updateTrackLevel(t, std::min(1.0f, smoothedL), std::min(1.0f, smoothedR));
    }

    // =====================================================================
    //  AutoDuck con sidechain entre pistas (master)
    // =====================================================================
    if (m_autoDuck->enabled() && m_autoDuck->controlTrack() >= 0 &&
        m_autoDuck->targetTrack() >= 0 &&
        m_autoDuck->controlTrack() != m_autoDuck->targetTrack()) {

        const int ctrlIdx = m_autoDuck->controlTrack();
        const int tgtIdx  = m_autoDuck->targetTrack();

        const auto ctrlSnap = m_trackModel->mixerSnapshot(ctrlIdx);
        const auto tgtSnap  = m_trackModel->mixerSnapshot(tgtIdx);

        const bool ctrlSilenced = !ctrlSnap.valid || ctrlSnap.muted ||
                                  (anySolo && !ctrlSnap.solo);
        const bool tgtSilenced  = !tgtSnap.valid || tgtSnap.muted ||
                                  (anySolo && !tgtSnap.solo);

        if (ctrlSilenced || tgtSilenced) {
            m_autoDuck->reset();
        } else {

        const qint64 ctrlFrames = m_trackModel->trackFrameCount(ctrlIdx);

        if (ctrlFrames > 0 && startFrame < ctrlFrames) {
            // Buffer temporal para el sidechain
            thread_local QVector<float> scBuf;
            if (scBuf.size() < nFrames * 2) scBuf.resize(nFrames * 2);
            std::memset(scBuf.data(), 0, sizeof(float) * nFrames * 2);

            if (unityRate) {
                m_trackModel->readMixSegment(ctrlIdx, startFrame, nFrames, scBuf.data());
            } else {
                const int srcN = srcFramesNeeded;
                thread_local QVector<float> scSeg;
                if (scSeg.size() < srcN * 2) scSeg.resize(srcN * 2);
                m_trackModel->readMixSegment(ctrlIdx, startFrame, srcN, scSeg.data());
                resampleLinearStereo(scBuf.data(), scSeg.constData(), srcN,
                                     nFrames, srcPhase, rate, 1.0f, 1.0f);
            }

            m_autoDuck->feedSidechain(scBuf.data(), nFrames, 2, SAMPLE_RATE);

            const qint64 tgtFrames = m_trackModel->trackFrameCount(tgtIdx);

            if (tgtFrames > 0 && startFrame < tgtFrames) {
                const float tgtGain = tgtSnap.gain;   // sin QVariantMap en el hilo RT
                const float tgtPan = m_trackModel->getTrackPan(tgtIdx);
                const float tgtGainL = std::min(1.0f, 1.0f - tgtPan);
                const float tgtGainR = std::min(1.0f, 1.0f + tgtPan);

                thread_local QVector<float> tgtBuf;
                if (tgtBuf.size() < nFrames * 2) tgtBuf.resize(nFrames * 2);
                std::memset(tgtBuf.data(), 0, sizeof(float) * nFrames * 2);

                // Leer audio de la pista target con readMixSegment
                thread_local QVector<float> tgtSegBuf;
                if (unityRate) {
                    if (tgtSegBuf.size() < nFrames * 2) tgtSegBuf.resize(nFrames * 2);
                    m_trackModel->readMixSegment(tgtIdx, startFrame, nFrames, tgtSegBuf.data());
                    for (int f = 0; f < nFrames; ++f) {
                        tgtBuf[f * 2 + 0] = tgtSegBuf[f * 2 + 0] * tgtGain * tgtGainL;
                        tgtBuf[f * 2 + 1] = tgtSegBuf[f * 2 + 1] * tgtGain * tgtGainR;
                    }
                } else {
                    const int srcN = srcFramesNeeded;
                    if (tgtSegBuf.size() < srcN * 2) tgtSegBuf.resize(srcN * 2);
                    m_trackModel->readMixSegment(tgtIdx, startFrame, srcN, tgtSegBuf.data());
                    resampleLinearStereo(tgtBuf.data(), tgtSegBuf.constData(), srcN,
                                         nFrames, srcPhase, rate,
                                         tgtGain * tgtGainL, tgtGain * tgtGainR);
                }

                // Restar contribución original de la pista objetivo del bus
                for (int f = 0; f < nFrames; ++f) {
                    out[f * 2 + 0] -= tgtBuf[f * 2 + 0];
                    out[f * 2 + 1] -= tgtBuf[f * 2 + 1];
                }

                // Aplicar duck al buffer de la pista objetivo
                m_autoDuck->processDuck(tgtBuf.data(), nFrames, 2, SAMPLE_RATE);

                // Sumar de nuevo la pista objetivo duckeada
                for (int f = 0; f < nFrames; ++f) {
                    out[f * 2 + 0] += tgtBuf[f * 2 + 0];
                    out[f * 2 + 1] += tgtBuf[f * 2 + 1];
                }
            }
        }
        } // else (tracks not silenced)
    }

    // Avanzar playhead con posible wrap por loop.
    // Con rate > 1 consumimos más frames del source por cada bloque de output.
    qint64 newPlayhead;
    bool loopWrapped = false;
    if (state == State::Playing || state == State::Recording) {
        qint64 current = m_playheadFrame.load(std::memory_order_relaxed);
        qint64 loopStart = m_loopStartFrame.load(std::memory_order_relaxed);
        qint64 loopEnd = m_loopEndFrame.load(std::memory_order_relaxed);
        while (true) {
            qint64 target = current + sourceAdvance;
            loopWrapped = false;
            if (state == State::Playing && loopEnd > loopStart && target >= loopEnd) {
                target = loopStart;
                loopWrapped = true;
            }
            if (m_playheadFrame.compare_exchange_weak(current, target, std::memory_order_relaxed)) {
                newPlayhead = target;
                break;
            }
        }
        // Guardar la fase fraccionaria para el siguiente bloque (solo si el
        // avance fue continuo; un salto de loop empieza en fase 0).
        if (!unityRate && !loopWrapped && current == startFrame) {
            m_rtSrcPhase = exactAdvance - double(sourceAdvance);
            m_rtPhaseHead = newPlayhead;
        } else {
            m_rtSrcPhase = 0.0;
            m_rtPhaseHead = -1;
        }
        m_mixStartFrame.store(startFrame, std::memory_order_relaxed);
        m_mixEndFrame.store(newPlayhead, std::memory_order_relaxed);
        m_mixCallbackNs.store(steadyClockNs(), std::memory_order_relaxed);
    } else {
        newPlayhead = m_playheadFrame.load(std::memory_order_relaxed);
    }

    // =====================================================================
    //  Cadena de efectos master
    // =====================================================================
    for (auto *fx : m_fxChain) {
        if (fx->enabled()) {
            fx->process(out, nFrames, CHANNELS, SAMPLE_RATE);
        }
    }

    // --- Medición de niveles post-FX (peak, no RMS) ---
    float peakL = 0.0f, peakR = 0.0f;
    for (int f = 0; f < nFrames; ++f) {
        // Hard-clip de seguridad final (el limitador ya lo hace, pero por si
        // está desactivado)
        out[f * 2 + 0] = std::max(-1.0f, std::min(1.0f, out[f * 2 + 0]));
        out[f * 2 + 1] = std::max(-1.0f, std::min(1.0f, out[f * 2 + 1]));
        const float al = std::abs(out[f * 2 + 0]);
        const float ar = std::abs(out[f * 2 + 1]);
        if (al > peakL) peakL = al;
        if (ar > peakR) peakR = ar;
    }

    atomicMaxFloat(m_peakAccumL, peakL);
    atomicMaxFloat(m_peakAccumR, peakR);
    m_peakAccumValid.store(true, std::memory_order_relaxed);

    if (state == State::Playing && newPlayhead >= maxFrameSeen && maxFrameSeen > 0) {
        QMetaObject::invokeMethod(this, "stop", Qt::QueuedConnection);
    }
}

// =========================================================================
//  UI timer
// =========================================================================
void AudioEngine::onUpdateTimer()
{
    {
        QMutexLocker lock(&m_playbackMutex);
        if (m_state == State::Playing) {
            const qint64 startF = m_mixStartFrame.load(std::memory_order_relaxed);
            const qint64 endF   = m_mixEndFrame.load(std::memory_order_relaxed);
            const qint64 cbNs   = m_mixCallbackNs.load(std::memory_order_relaxed);
            if (endF > startF && cbNs > 0) {
                const double elapsedSec = std::max(0.0, double(steadyClockNs() - cbNs) * 1e-9);
                const double advanceFrames = elapsedSec * SAMPLE_RATE
                    * double(m_playbackRate.load(std::memory_order_relaxed));
                const double interpFrame = std::min(double(endF), double(startF) + advanceFrames);
                m_currentTime = interpFrame / SAMPLE_RATE;
            } else {
                m_currentTime = double(m_playheadFrame.load(std::memory_order_relaxed)) / SAMPLE_RATE;
            }
        } else {
            m_currentTime = double(m_playheadFrame.load(std::memory_order_relaxed)) / SAMPLE_RATE;
        }
    }
    emit timeChanged();

    // Emit samplesRecorded in the SAME tick as timeChanged so QML
    // updates the cursor and waveform in the same render frame.
    if (m_state == State::Recording)
        emit samplesRecordedChanged();

    if (m_peakAccumValid.exchange(false, std::memory_order_relaxed)) {
        const float peakL = m_peakAccumL.exchange(0.0f, std::memory_order_relaxed);
        const float peakR = m_peakAccumR.exchange(0.0f, std::memory_order_relaxed);
        // Smoothed peak: sube instantáneamente, baja suavemente (como las pistas)
        m_masterLeftLevel  = (peakL > m_masterLeftLevel)  ? peakL : (m_masterLeftLevel * 0.85f + peakL * 0.15f);
        m_masterRightLevel = (peakR > m_masterRightLevel) ? peakR : (m_masterRightLevel * 0.85f + peakR * 0.15f);
    } else {
        m_masterLeftLevel  *= 0.85f;
        m_masterRightLevel *= 0.85f;
    }
    emit levelsChanged();

    if (m_trackModel) {
        // Señales de la grabación en vivo (antes se emitían desde el hilo de
        // audio en writeSamplesAt).
        m_trackModel->flushLiveRecordingUpdates();
        emit m_trackModel->trackLevelsChanged();
    }
}

QVector<float> AudioEngine::trackSamples(int trackIndex) const
{
    if (!m_trackModel) return {};
    return m_trackModel->trackSamples(trackIndex);
}

int AudioEngine::totalFrames() const
{
    if (!m_trackModel) return 0;
    qint64 maxFrames = 0;
    for (int i = 0; i < m_trackModel->rowCount(); ++i) {
        maxFrames = std::max(maxFrames, m_trackModel->trackFrameCount(i));
    }
    return int(maxFrames);
}
