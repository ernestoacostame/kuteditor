#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

/**
 * RecordRing: cola SPSC lock-free (un productor = callback de audio, un
 * consumidor = hilo de volcado de la grabación) para una pista armada.
 *
 * - Capacidad potencia de dos, en floats, reservada (y tocada) al crearla en
 *   el hilo GUI: push() nunca asigna memoria ni bloquea.
 * - Cada bloque va precedido de una cabecera {frame de inicio en la línea de
 *   tiempo, nº de frames} para que el consumidor coloque los samples con
 *   precisión de muestra aunque se hayan descartado bloques (overflow): el
 *   hueco se rellena con silencio y la toma no se desincroniza.
 * - Si no cabe el bloque entero, push() devuelve false (el llamador cuenta el
 *   overflow); nunca se escribe medio bloque.
 */
class RecordRing {
public:
    static constexpr int kHeaderFloats = 4;   // qint64 start + int32 frames + pad

    RecordRing(int trackIndex, int channels, std::size_t capacityPow2Floats)
        : m_trackIndex(trackIndex), m_channels(channels),
          m_capacity(roundUpPow2(capacityPow2Floats)), m_mask(m_capacity - 1),
          m_buf(new float[m_capacity]()) {}   // () = valor cero → páginas ya tocadas

    RecordRing(const RecordRing &) = delete;
    RecordRing &operator=(const RecordRing &) = delete;

    int trackIndex() const { return m_trackIndex; }
    int channels() const { return m_channels; }
    std::size_t capacity() const { return m_capacity; }

    // ---- Productor (hilo de audio) -----------------------------------------
    bool push(std::int64_t startFrame, const float *interleaved, int nFrames) {
        if (nFrames <= 0 || !interleaved) return true;
        const std::size_t dataFloats = std::size_t(nFrames) * std::size_t(m_channels);
        const std::size_t need = kHeaderFloats + dataFloats;
        const std::size_t w = m_write.load(std::memory_order_relaxed);
        const std::size_t r = m_read.load(std::memory_order_acquire);
        if (need > m_capacity - (w - r)) return false;

        float hdr[kHeaderFloats] = {0.f, 0.f, 0.f, 0.f};
        const std::int32_t n32 = nFrames;
        std::memcpy(&hdr[0], &startFrame, sizeof(startFrame));
        std::memcpy(&hdr[2], &n32, sizeof(n32));
        copyIn(w, hdr, kHeaderFloats);
        copyIn(w + kHeaderFloats, interleaved, dataFloats);
        m_write.store(w + need, std::memory_order_release);
        return true;
    }

    // ---- Consumidor (hilo de volcado) --------------------------------------
    // Lee la cabecera del siguiente bloque sin consumirlo. false si vacío.
    bool peekHeader(std::int64_t &startFrame, int &nFrames) const {
        const std::size_t r = m_read.load(std::memory_order_relaxed);
        const std::size_t w = m_write.load(std::memory_order_acquire);
        if (w - r < std::size_t(kHeaderFloats)) return false;
        float hdr[kHeaderFloats];
        copyOut(r, hdr, kHeaderFloats);
        std::int32_t n32 = 0;
        std::memcpy(&startFrame, &hdr[0], sizeof(startFrame));
        std::memcpy(&n32, &hdr[2], sizeof(n32));
        nFrames = n32;
        return true;
    }
    // Copia los samples del bloque cuya cabecera se acaba de leer y lo consume.
    void popBlock(float *dst, int nFrames) {
        const std::size_t r = m_read.load(std::memory_order_relaxed);
        const std::size_t dataFloats = std::size_t(nFrames) * std::size_t(m_channels);
        copyOut(r + kHeaderFloats, dst, dataFloats);
        m_read.store(r + kHeaderFloats + dataFloats, std::memory_order_release);
    }

    // ---- Estadísticas ------------------------------------------------------
    // Frames entregados por el dispositivo (escritos o descartados): posición
    // del siguiente bloque relativa al inicio de la toma. Solo el productor
    // lo incrementa.
    std::atomic<std::int64_t> framesDelivered{0};
    std::atomic<std::int64_t> droppedFrames{0};
    std::atomic<std::int64_t> droppedBlocks{0};
    // true si el último bloque entregado se descartó (la toma acaba antes de
    // lo entregado y hay que completar la cola con silencio).
    std::atomic<bool> lastBlockDropped{false};

private:
    static std::size_t roundUpPow2(std::size_t v) {
        std::size_t p = 1024;
        while (p < v) p <<= 1;
        return p;
    }
    void copyIn(std::size_t pos, const float *src, std::size_t n) {
        if (n == 0) return;
        const std::size_t i = pos & m_mask;
        const std::size_t first = (n < m_capacity - i) ? n : (m_capacity - i);
        std::memcpy(m_buf.get() + i, src, first * sizeof(float));
        if (n > first) std::memcpy(m_buf.get(), src + first, (n - first) * sizeof(float));
    }
    void copyOut(std::size_t pos, float *dst, std::size_t n) const {
        if (n == 0 || !dst) return;
        const std::size_t i = pos & m_mask;
        const std::size_t first = (n < m_capacity - i) ? n : (m_capacity - i);
        std::memcpy(dst, m_buf.get() + i, first * sizeof(float));
        if (n > first) std::memcpy(dst + first, m_buf.get(), (n - first) * sizeof(float));
    }

    const int m_trackIndex;
    const int m_channels;
    const std::size_t m_capacity;
    const std::size_t m_mask;
    std::unique_ptr<float[]> m_buf;
    // Índices monótonos (en floats); el wrap se hace con la máscara.
    alignas(64) std::atomic<std::size_t> m_write{0};
    alignas(64) std::atomic<std::size_t> m_read{0};
};
