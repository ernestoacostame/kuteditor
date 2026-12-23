#include "TrackModel.h"
#include "audio/AudioEngine.h"
#include "audio/TrackFxChain.h"
#include "audio/fx/RNNoiseEffect.h"
#include "transcription/RNNoiseWorker.h"

#include <QColor>
#include <QCoreApplication>
#include <QtConcurrent>
#include <QPointer>
#include <QDataStream>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QMutexLocker>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryFile>
#include "audio/KutScratch.h"
#include <QUrl>
#include <QVariantMap>
#include <algorithm>
#include <cmath>

#ifdef HAVE_SAMPLERATE
#include <samplerate.h>
#endif

#if defined(Q_OS_MAC) || defined(HAVE_COREAUDIO)
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#endif
#include <QThread>
#include <QWaitCondition>

class RecoveryWorker : public QThread {
public:
    RecoveryWorker(QObject *parent = nullptr) : QThread(parent), m_running(true) {
        m_recoveryDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/recovery";
        QDir().mkpath(m_recoveryDir);
        start();
    }

    ~RecoveryWorker() {
        {
            QMutexLocker lock(&m_mutex);
            m_running = false;
            m_cond.wakeAll();
        }
        wait();
    }

    void queueStart(int trackIdx, int sourceIdx, int sampleRate, int channels) {
        QMutexLocker lock(&m_mutex);
        WriteTask task;
        task.type = WriteTask::Start;
        task.trackIdx = trackIdx;
        task.sourceIdx = sourceIdx;
        task.sampleRate = sampleRate;
        task.channels = channels;
        m_queue.append(task);
        m_cond.wakeOne();
    }

    void queueWrite(int trackIdx, int sourceIdx, const float *data, int size) {
        QMutexLocker lock(&m_mutex);
        WriteTask task;
        task.type = WriteTask::Write;
        task.trackIdx = trackIdx;
        task.sourceIdx = sourceIdx;
        task.samples.resize(size);
        std::memcpy(task.samples.data(), data, size * sizeof(float));
        m_queue.append(task);
        m_cond.wakeOne();
    }

    void queueStop(int trackIdx, int sourceIdx) {
        QMutexLocker lock(&m_mutex);
        WriteTask task;
        task.type = WriteTask::Stop;
        task.trackIdx = trackIdx;
        task.sourceIdx = sourceIdx;
        m_queue.append(task);
        m_cond.wakeOne();
    }

protected:
    void run() override {
        while (true) {
            WriteTask task;
            {
                QMutexLocker lock(&m_mutex);
                while (m_queue.isEmpty() && m_running) {
                    m_cond.wait(&m_mutex);
                }
                if (!m_running && m_queue.isEmpty()) {
                    break;
                }
                task = m_queue.takeFirst();
            }

            processTask(task);
        }
        
        // Clean up any remaining open files
        for (auto &f : m_openFiles) {
            if (f.file && f.file->isOpen()) {
                f.file->close();
            }
        }
    }

private:
    struct WriteTask {
        enum Type { Start, Write, Stop };
        Type type;
        int trackIdx = -1;
        int sourceIdx = -1;
        int sampleRate = 48000;
        int channels = 2;
        QVector<float> samples;
    };

    bool m_running;
    QList<WriteTask> m_queue;
    QMutex m_mutex;
    QWaitCondition m_cond;
    QString m_recoveryDir;

    struct FileInfo {
        std::shared_ptr<QFile> file;
        int channels = 2;
        int sampleRate = 48000;
        qint64 totalFrames = 0;
    };
    QMap<QPair<int, int>, FileInfo> m_openFiles;

    void processTask(const WriteTask &task) {
        QPair<int, int> key(task.trackIdx, task.sourceIdx);
        if (task.type == WriteTask::Start) {
            QString filePath = QString("%1/track%2_src%3.wav").arg(m_recoveryDir).arg(task.trackIdx).arg(task.sourceIdx);
            
            // Delete old file if exists
            if (QFile::exists(filePath)) {
                QFile::remove(filePath);
            }

            auto file = std::make_shared<QFile>(filePath);
            if (file->open(QIODevice::WriteOnly)) {
                FileInfo info;
                info.file = file;
                info.channels = task.channels;
                info.sampleRate = task.sampleRate;
                info.totalFrames = 0;

#pragma pack(push, 1)
                struct WavHeader {
                    char riff[4] = {'R', 'I', 'F', 'F'};
                    quint32 riffSize = 36;
                    char wave[4] = {'W', 'A', 'V', 'E'};
                    char fmt[4] = {'f', 'm', 't', ' '};
                    quint32 fmtSize = 16;
                    quint16 audioFormat = 3; // IEEE float
                    quint16 channels = 2;
                    quint32 sampleRate = 48000;
                    quint32 byteRate = 48000 * 2 * 4;
                    quint16 blockAlign = 2 * 4;
                    quint16 bitsPerSample = 32;
                    char data[4] = {'d', 'a', 't', 'a'};
                    quint32 dataSize = 0;
                };
#pragma pack(pop)

                WavHeader hdr;
                hdr.channels = task.channels;
                hdr.sampleRate = task.sampleRate;
                hdr.byteRate = task.sampleRate * task.channels * 4;
                hdr.blockAlign = task.channels * 4;
                hdr.riffSize = 36;
                hdr.dataSize = 0;

                file->write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
                file->flush();

                m_openFiles[key] = info;
            } else {
                qWarning() << "[RecoveryWorker] No se pudo abrir archivo de recuperación:" << filePath;
            }
        } else if (task.type == WriteTask::Write) {
            if (!m_openFiles.contains(key)) return;
            FileInfo &info = m_openFiles[key];
            if (info.file && info.file->isOpen()) {
                info.file->write(reinterpret_cast<const char*>(task.samples.constData()), task.samples.size() * sizeof(float));
                
                int nFrames = task.samples.size() / info.channels;
                info.totalFrames += nFrames;

                quint32 dataSize = info.totalFrames * info.channels * sizeof(float);
                quint32 riffSize = 36 + dataSize;

                // Update WAV header sizes safely in Little Endian without QDataStream
                qint64 currentPos = info.file->pos();
                if (info.file->seek(4)) {
                    char bytes[4];
                    bytes[0] = riffSize & 0xFF;
                    bytes[1] = (riffSize >> 8) & 0xFF;
                    bytes[2] = (riffSize >> 16) & 0xFF;
                    bytes[3] = (riffSize >> 24) & 0xFF;
                    info.file->write(bytes, 4);
                }
                if (info.file->seek(40)) {
                    char bytes[4];
                    bytes[0] = dataSize & 0xFF;
                    bytes[1] = (dataSize >> 8) & 0xFF;
                    bytes[2] = (dataSize >> 16) & 0xFF;
                    bytes[3] = (dataSize >> 24) & 0xFF;
                    info.file->write(bytes, 4);
                }
                info.file->seek(currentPos);
                info.file->flush();
            }
        } else if (task.type == WriteTask::Stop) {
            if (m_openFiles.contains(key)) {
                FileInfo &info = m_openFiles[key];
                if (info.file && info.file->isOpen()) {
                    info.file->close();
                }
                m_openFiles.remove(key);
            }
        }
    }
};

TrackModel::TrackModel(QObject *parent) : QAbstractListModel(parent) {
  m_recoveryWorker = new RecoveryWorker(this);
}

// ============================================================================
//  Qt model boilerplate
// ============================================================================
int TrackModel::rowCount(const QModelIndex &parent) const {
  Q_UNUSED(parent);
  QMutexLocker lock(&m_bufMutex);
  return m_tracks.size();
}

QVariant TrackModel::data(const QModelIndex &index, int role) const {
  if (!isValidIndex(index.row()))
    return {};
  const Track &t = m_tracks[index.row()];
  switch (role) {
  case NameRole:
    return t.name;
  case ColorRole:
    return t.color;
  case InputDeviceRole:
    return t.inputDeviceId;
  case InputDeviceNameRole:
    return t.inputDeviceName;
  case InputChannelIndexRole:
    return t.inputChannelIndex;
  case InputModeRole:
    return t.inputMode;
  case GainRole:
    return t.gain;
  case PanRole:
    return t.pan;
  case MutedRole:
    return t.muted;
  case SoloRole:
    return t.solo;
  case ArmedRole:
    return t.armed;
  case DurationRole: {
    QMutexLocker lock(&m_bufMutex);
    const qint64 frames = trackFrameCount(index.row());
    return t.clips.isEmpty() || t.clips[0].sourceIdx < 0
               ? 0.0
               : double(frames) / t.sources.first().sampleRate;
  }
  case HasAudioRole: {
    QMutexLocker lock(&m_bufMutex);
    return !t.clips.isEmpty();
  }
  }
  return {};
}

bool TrackModel::setData(const QModelIndex &index, const QVariant &value,
                         int role) {
  if (!isValidIndex(index.row()))
    return false;
  Track &t = m_tracks[index.row()];
  bool ok = false;
  switch (role) {
  case NameRole:
    t.name = value.toString();
    ok = true;
    break;
  case ColorRole:
    t.color = value.value<QColor>();
    ok = true;
    break;
  case GainRole:
    t.gain = value.toFloat();
    ok = true;
    break;
  case PanRole:
    t.pan = std::max(-1.0f, std::min(1.0f, value.toFloat()));
    ok = true;
    break;
  case MutedRole:
    t.muted = value.toBool();
    ok = true;
    break;
  case SoloRole:
    t.solo = value.toBool();
    ok = true;
    break;
  case ArmedRole:
    t.armed = value.toBool();
    ok = true;
    break;
  default:
    break;
  }
  if (ok)
    emit dataChanged(index, index, {role});
  return ok;
}

QHash<int, QByteArray> TrackModel::roleNames() const {
  return {
      {NameRole, "name"},
      {ColorRole, "color"},
      {InputDeviceRole, "inputDevice"},
      {InputDeviceNameRole, "inputDeviceName"},
      {InputChannelIndexRole, "inputChannelIndex"},
      {InputModeRole, "inputMode"},
      {GainRole, "gain"},
      {PanRole, "pan"},
      {MutedRole, "muted"},
      {SoloRole, "solo"},
      {ArmedRole, "armed"},
      {DurationRole, "duration"},
      {HasAudioRole, "hasAudio"},
  };
}

void TrackModel::emitRowChanged(int row, const QVector<int> &roles) {
  const QModelIndex idx = index(row);
  emit dataChanged(idx, idx, roles);
}

// ============================================================================
//  Mutaciones de pistas
// ============================================================================
// (Re)carga el mipmap de un source. Con mmap NO copia el buffer a RAM: el
// mipmap lee del mapeo y lo mantiene vivo como owner (detachSamples descuenta
// esa referencia al decidir si hay que copiar antes de escribir).
static void loadSourceMipmap(TrackModel::AudioSource &src) {
  if (!src.mipmap)
    src.mipmap = std::make_shared<AudioMipmap>();
  if (src.isMmapped()) {
    src.mipmap->loadExternal(src.mmapBuffer->constData(),
                             qint64(src.mmapBuffer->size()), src.channels,
                             src.sampleRate, src.mmapBuffer);
  } else {
    src.mipmap->loadFromVector(src.samplesVec(), src.channels, src.sampleRate);
  }
}

void TrackModel::addTrack(const QString &name, const QColor &color) {
  beginInsertRows(QModelIndex(), m_tracks.size(), m_tracks.size());
  Track t;
  t.name = name;
  if (color.isValid()) {
    t.color = color;
  } else {
    // Paleta cíclica de colores para que se distingan.
    static const QColor palette[] = {QColor("#e74c3c"), QColor("#3498db"),
                                     QColor("#2ecc71"), QColor("#f39c12"),
                                     QColor("#9b59b6"), QColor("#1abc9c"),
                                     QColor("#e67e22"), QColor("#34495e")};
    t.color = palette[m_tracks.size() % 8];
  }
  t.fxChain = new TrackFxChain(this);
  connectFxChain(t.fxChain);
  {
    QMutexLocker lock(&m_bufMutex);   // el hilo de audio itera m_tracks
    m_tracks.append(t);
  }
  endInsertRows();
  emit countChanged();
  qDebug() << "[TrackModel] Pista añadida:" << name;
}

void TrackModel::insertTrackAt(int index, const QString &name) {
  if (index < 0)
    index = 0;
  if (index > m_tracks.size())
    index = m_tracks.size();
  beginInsertRows(QModelIndex(), index, index);
  Track t;
  t.name = name;
  static const QColor palette[] = {QColor("#e74c3c"), QColor("#3498db"),
                                   QColor("#2ecc71"), QColor("#f39c12"),
                                   QColor("#9b59b6"), QColor("#1abc9c"),
                                   QColor("#e67e22"), QColor("#34495e")};
  t.color = palette[index % 8];
  t.fxChain = new TrackFxChain(this);
  connectFxChain(t.fxChain);
  {
    QMutexLocker lock(&m_bufMutex);
    m_tracks.insert(index, t);
  }
  endInsertRows();
  emit countChanged();
}

void TrackModel::removeTrack(int index) {
  if (!isValidIndex(index))
    return;
  beginRemoveRows(QModelIndex(), index, index);
  Track removed;
  {
    // Bajo el mutex: el hilo de audio no puede estar iterando la pista.
    // La pista se destruye fuera del lock (libera buffers grandes).
    QMutexLocker lock(&m_bufMutex);
    removed = std::move(m_tracks[index]);
    m_tracks.remove(index);
  }
  endRemoveRows();
  // Ya no es alcanzable desde el hilo de audio: liberar la cadena FX
  // (antes se filtraba con sus ~17 QObjects).
  if (removed.fxChain)
    removed.fxChain->deleteLater();
  emit countChanged();
  emit armedChanged();
}

void TrackModel::detachSamples(AudioSource &s, int trackIndex) {
  bool detached = false;
  if (s.isMmapped()) {
    // El mipmap puede retener el buffer (loadExternal): no cuenta como copia.
    long owners = s.mmapBuffer.use_count();
    if (s.mipmap && s.mipmap->externalOwner() ==
                        static_cast<const void *>(s.mmapBuffer.get()))
      --owners;
    if (owners > 1) {
      auto nb = std::make_shared<MmapAudioBuffer>();
      if (nb->fromVector(s.mmapBuffer->constData(), s.mmapBuffer->size())) {
        s.mmapBuffer = std::move(nb);
      } else {
        auto v = std::make_shared<QVector<float>>(qsizetype(s.samplesSize()));
        std::memcpy(v->data(), s.samplesConstData(),
                    size_t(s.samplesSize()) * sizeof(float));
        s.mmapBuffer.reset();
        s.samples = std::move(v);
      }
      detached = true;
    }
  } else if (s.samples && s.samples.use_count() > 1) {
    s.samples = std::make_shared<QVector<float>>(*s.samples);
    detached = true;
  }
  // El mipmap compartido sigue sirviendo a las otras copias; esta necesita
  // uno propio (los llamadores lo recargan tras modificar los samples).
  if (detached)
    s.mipmap = std::make_shared<AudioMipmap>();
  // La caché de RNNoise corresponde a los samples anteriores: soltar la
  // referencia (no clear(): está compartida) y reprocesar.
  if (s.processedSamples) {
    s.processedSamples.reset();
    QMetaObject::invokeMethod(this, "checkRNNoiseProcessing",
                              Qt::QueuedConnection, Q_ARG(int, trackIndex));
  }
}

void TrackModel::connectFxChain(TrackFxChain *fx) {
  if (!fx)
    return;
  connect(fx, &TrackFxChain::changed, this, [this, fx]() {
    for (int i = 0; i < m_tracks.size(); ++i) {
      if (m_tracks[i].fxChain == fx) {
        // Trigger a non-const method to check and start workers
        QMetaObject::invokeMethod(this, "checkRNNoiseProcessing",
                                  Qt::QueuedConnection, Q_ARG(int, i));
        break;
      }
    }
  });
}

void TrackModel::updateTrackColor(int index, const QColor &color) {
  if (!isValidIndex(index))
    return;
  m_tracks[index].color = color;
  emitRowChanged(index, {ColorRole});
}

void TrackModel::updateInputDevice(int index, const QString &deviceId,
                                   const QString &deviceName) {
  if (!isValidIndex(index))
    return;
  Track &t = m_tracks[index];
  if (t.inputDeviceId == deviceId && t.inputDeviceName == deviceName)
    return;
  t.inputDeviceId = deviceId;
  t.inputDeviceName = deviceName;
  emitRowChanged(index, {InputDeviceRole, InputDeviceNameRole});
  emit trackDeviceChanged(index, deviceId);
}

void TrackModel::updateInputChannel(int index, int mode, int channelIndex) {
  if (!isValidIndex(index))
    return;
  Track &t = m_tracks[index];
  t.inputMode = mode;
  t.inputChannelIndex = channelIndex;
  emitRowChanged(index, {InputModeRole, InputChannelIndexRole});
  emit trackDeviceChanged(index, t.inputDeviceId);
}

void TrackModel::updateGain(int index, float gain) {
  if (!isValidIndex(index))
    return;
  if (gain < 0)
    gain = 0;
  m_tracks[index].gain = gain;
  emitRowChanged(index, {GainRole});
}

void TrackModel::updatePan(int index, float pan) {
  if (!isValidIndex(index))
    return;
  pan = std::max(-1.0f, std::min(1.0f, pan));
  m_tracks[index].pan = pan;
  emitRowChanged(index, {PanRole});
}

void TrackModel::toggleMute(int index) {
  if (!isValidIndex(index))
    return;
  m_tracks[index].muted = !m_tracks[index].muted;
  emitRowChanged(index, {MutedRole});
}

void TrackModel::toggleSolo(int index) {
  if (!isValidIndex(index))
    return;
  m_tracks[index].solo = !m_tracks[index].solo;
  emitRowChanged(index, {SoloRole});
}

void TrackModel::setArmed(int index, bool armed) {
  if (!isValidIndex(index))
    return;
  if (m_tracks[index].armed == armed)
    return;
  m_tracks[index].armed = armed;
  emitRowChanged(index, {ArmedRole});
  emit armedChanged();
  emit trackArmedChanged(index, armed);
}

void TrackModel::toggleArmed(int index) {
  if (!isValidIndex(index))
    return;
  setArmed(index, !m_tracks[index].armed);
}

void TrackModel::updateTrackName(int index, const QString &name) {
  if (!isValidIndex(index))
    return;
  m_tracks[index].name = name;
  emitRowChanged(index, {NameRole});
}

void TrackModel::moveTrack(int from, int to) {
  if (!isValidIndex(from) || to < 0 || to >= m_tracks.size())
    return;
  if (from == to)
    return;
  const int n = m_tracks.size();
  if (from < to) {
    beginMoveRows(QModelIndex(), from, from, QModelIndex(), to + 1);
  } else {
    beginMoveRows(QModelIndex(), from, from, QModelIndex(), to);
  }
  {
    QMutexLocker lock(&m_bufMutex);
    m_tracks.move(from, to);
  }
  endMoveRows();
  emit countChanged();
}

QVariantMap TrackModel::getTrackData(int index) const {
  QVariantMap m;
  QMutexLocker outerLock(&m_bufMutex);
  if (!isValidIndex(index))
    return m;
  const Track &t = m_tracks[index];
  m["name"] = t.name;
  m["color"] = t.color;
  m["inputDevice"] = t.inputDeviceId;
  m["inputDeviceName"] = t.inputDeviceName;
  m["inputMode"] = t.inputMode;
  m["inputChannelIndex"] = t.inputChannelIndex;
  m["gain"] = t.gain;
  m["pan"] = t.pan;
  m["muted"] = t.muted;
  m["solo"] = t.solo;
  m["armed"] = t.armed;
  {
    QMutexLocker lock(&m_bufMutex);
    const qint64 frames = trackFrameCount(index);
    const int sr = t.sources.isEmpty() ? 48000 : t.sources.first().sampleRate;
    m["duration"] = double(frames) / sr;
    m["hasAudio"] = !t.clips.isEmpty();
  }
  return m;
}

void TrackModel::clearAudio(int index) {
  if (!isValidIndex(index))
    return;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];
    t.sources.clear();
    t.clips.clear();
    t.recordingClipIdx = -1;
    invalidateFlatCache(t);
  }
  emitRowChanged(index, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(index);
}

TrackFxChain *TrackModel::trackFxChain(int index) {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return nullptr;
  Track &t = m_tracks[index];
  if (!t.fxChain) {
    t.fxChain = new TrackFxChain(this);
    connectFxChain(t.fxChain);
  }
  return t.fxChain;
}

TrackFxChain *TrackModel::trackFxChainIfExists(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return nullptr;
  return m_tracks[index].fxChain;
}

int TrackModel::armedCount() const {
  int n = 0;
  for (const auto &t : m_tracks)
    if (t.armed)
      n++;
  return n;
}

QList<int> TrackModel::armedTrackIndices() const {
  QList<int> out;
  for (int i = 0; i < m_tracks.size(); ++i)
    if (m_tracks[i].armed)
      out.append(i);
  return out;
}

QString TrackModel::trackDeviceId(int index) const {
  if (!isValidIndex(index))
    return {};
  return m_tracks[index].inputDeviceId;
}

TrackModel::MixerSnapshot TrackModel::mixerSnapshot(int index) const {
  MixerSnapshot s;
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return s;
  const Track &t = m_tracks[index];
  s.valid = true;
  s.muted = t.muted;
  s.solo = t.solo;
  s.armed = t.armed;
  s.gain = t.gain;
  s.pan = t.pan;
  return s;
}

bool TrackModel::anyTrackInSolo() const {
  QMutexLocker lock(&m_bufMutex);
  for (const auto &t : m_tracks)
    if (t.solo)
      return true;
  return false;
}

// ============================================================================
//  Helpers internos sobre clips
// ============================================================================
void TrackModel::invalidateFlatCache(Track &t) {
  t.flatCacheValid = false;
  t.flatCache.clear();
  t.flatCache.squeeze();
}

qint64 TrackModel::trackFrameCount(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return 0;
  const Track &t = m_tracks[index];
  qint64 maxEnd = 0;
  for (const auto &c : t.clips) {
    const qint64 end = c.timelineStart + c.length;
    if (end > maxEnd)
      maxEnd = end;
  }
  return maxEnd;
}

void TrackModel::rebuildFlatCache(const Track &t) const {
  // Construir un buffer interleaved continuo a partir de los clips.
  // Brechas = silencio.
  if (t.sources.isEmpty() || t.clips.isEmpty()) {
    t.flatCache.clear();
    t.flatCacheValid = true;
    return;
  }
  const int ch = t.sources.first().channels;

  qint64 totalFrames = 0;
  for (const auto &c : t.clips) {
    totalFrames = std::max(totalFrames, c.timelineStart + c.length);
  }
  t.flatCache.fill(0.0f, totalFrames * ch);

  for (const auto &c : t.clips) {
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      continue;
    if (c.muted)
      continue;
    const auto &src = t.sources[c.sourceIdx];
    const qint64 srcTotalFrames = src.channels > 0 ? (src.samplesSize() / src.channels) : 0;
    const qint64 copyN =
        std::min<qint64>(c.length, srcTotalFrames - c.sourceOffset);
    if (copyN <= 0 || c.sourceOffset < 0 || c.sourceOffset >= srcTotalFrames)
      continue;

    // Punteros al origen y destino
    const float *srcBuf = src.samplesConstData() + c.sourceOffset * src.channels;
    float *dst = t.flatCache.data() + c.timelineStart * ch;
    const int srcCh = src.channels;

    // Determinar wet/dry del denoiser si aplica
    const float *wetBuf = nullptr;
    float denoiseMix = 0.0f;
    if (t.fxChain && t.fxChain->deNoiser() &&
        t.fxChain->deNoiser()->enabled()) {
      denoiseMix = t.fxChain->deNoiser()->reduction();
      if (denoiseMix > 0.0f &&
          src.processedVec().size() == src.samplesSize()) {
        wetBuf = src.processedVec().constData() + c.sourceOffset * src.channels;
      } else {
        denoiseMix = 0.0f;
      }
    }

    auto getSrcSample = [&](qint64 frameIdx, int channelIdx) -> float {
      float s = 0.0f;
      if (srcCh == ch) {
        s = srcBuf[frameIdx * srcCh + channelIdx];
        if (wetBuf) {
          s = s * (1.0f - denoiseMix) + wetBuf[frameIdx * srcCh + channelIdx] * denoiseMix;
        }
      } else if (srcCh == 1 && ch == 2) {
        s = srcBuf[frameIdx];
        if (wetBuf) {
          s = s * (1.0f - denoiseMix) + wetBuf[frameIdx] * denoiseMix;
        }
      } else if (srcCh == 2 && ch == 1) {
        s = 0.5f * (srcBuf[frameIdx * 2] + srcBuf[frameIdx * 2 + 1]);
        if (wetBuf) {
          float ws = 0.5f * (wetBuf[frameIdx * 2] + wetBuf[frameIdx * 2 + 1]);
          s = s * (1.0f - denoiseMix) + ws * denoiseMix;
        }
      } else {
        int cIdx = std::min(channelIdx, srcCh - 1);
        s = srcBuf[frameIdx * srcCh + cIdx];
        if (wetBuf) {
          s = s * (1.0f - denoiseMix) + wetBuf[frameIdx * srcCh + cIdx] * denoiseMix;
        }
      }
      return s;
    };

    if (!c.envelope.isEmpty()) {
      // Envelope mode: add with envelope gain
      const double sr = src.sampleRate > 0 ? double(src.sampleRate) : 48000.0;
      int envIdx = 0;
      const int nNodes = c.envelope.size();
      for (qint64 i = 0; i < copyN; ++i) {
        const double tSec = double(i) / sr;
        float g = 1.0f;
        if (nNodes == 1) {
          g = c.envelope[0].y();
        } else {
          while (envIdx < nNodes - 1 && tSec >= c.envelope[envIdx + 1].x()) {
            envIdx++;
          }
          if (envIdx == 0 && tSec <= c.envelope[0].x()) {
            g = c.envelope[0].y();
          } else if (envIdx >= nNodes - 1) {
            g = c.envelope[nNodes - 1].y();
          } else {
            const double t0 = c.envelope[envIdx].x();
            const float v0 = c.envelope[envIdx].y();
            const double t1 = c.envelope[envIdx + 1].x();
            const float v1 = c.envelope[envIdx + 1].y();
            const double frac = (tSec - t0) / (t1 - t0);
            g = float(v0 + frac * (v1 - v0));
          }
        }
        for (int k = 0; k < ch; ++k) {
          dst[i * ch + k] += getSrcSample(i, k) * g;
        }
      }
    } else {
      // Fade in / fade out mode: add with fade gain
      const float cg = c.gain;
      const qint64 fin = std::min<qint64>(c.fadeInLen, copyN);
      // fin + fout <= copyN: si se solapan, ambos bucles sumarían sobre las
      // mismas muestras (hasta +6 dB) y el export sonaría distinto que el
      // playback (readMixSegment usa else-if).
      const qint64 fout = std::min<qint64>(c.fadeOutLen, copyN - fin);
      // Rampa de fade-out con su longitud completa (como readMixSegment).
      const qint64 foutRamp = std::max<qint64>(1, std::min<qint64>(c.fadeOutLen, copyN));

      // Fade-in region
      for (qint64 i = 0; i < fin; ++i) {
        const float g = float(i + 1) / float(fin) * cg;
        for (int k = 0; k < ch; ++k) {
          dst[i * ch + k] += getSrcSample(i, k) * g;
        }
      }
      // Sustain region (between fade-in and fade-out)
      const qint64 sustainN = (copyN - fout) - fin;
      if (sustainN > 0) {
        for (qint64 i = fin; i < fin + sustainN; ++i) {
          for (int k = 0; k < ch; ++k) {
            dst[i * ch + k] += getSrcSample(i, k) * cg;
          }
        }
      }
      // Fade-out region
      for (qint64 i = 0; i < fout; ++i) {
        const float g = float(fout - i) / float(foutRamp) * cg;
        const qint64 f = copyN - fout + i;
        for (int k = 0; k < ch; ++k) {
          dst[f * ch + k] += getSrcSample(f, k) * g;
        }
      }
    }
  }
  t.flatCacheValid = true;
}

void TrackModel::updateSourcePeaksInRange(AudioSource &src, qint64 fromFrame,
                                          qint64 toFrame) {
  if (src.channels <= 0)
    return;
  const qint64 totalFrames = src.samplesSize() / src.channels;
  if (totalFrames <= 0)
    return;

  fromFrame = std::max<qint64>(0, fromFrame);
  toFrame = std::min<qint64>(totalFrames, toFrame);
  if (toFrame <= fromFrame)
    return;

  const qint64 firstWin = fromFrame / PEAK_WINDOW_FRAMES;
  const qint64 lastWin = (toFrame - 1) / PEAK_WINDOW_FRAMES;
  const qint64 needed = lastWin + 1;
  if (src.peaks.size() < needed)
    src.peaks.resize(needed);

  const float *sData = src.samplesConstData();
  const int channels = src.channels;

  for (qint64 w = firstWin; w <= lastWin; ++w) {
    const qint64 wStart = w * PEAK_WINDOW_FRAMES;
    const qint64 wEnd =
        std::min<qint64>(wStart + PEAK_WINDOW_FRAMES, totalFrames);
    float maxAbs = 0.0f;
    const float *ptr = sData + wStart * channels;
    const qint64 numSamples = (wEnd - wStart) * channels;
    for (qint64 i = 0; i < numSamples; ++i) {
      const float v = std::fabs(ptr[i]);
      if (v > maxAbs)
        maxAbs = v;
    }
    src.peaks[w] = std::min(1.0f, maxAbs);
  }
}

// ============================================================================
//  Grabación: begin / write / finish
// ============================================================================
// Reserva inicial de cada toma (segundos).
static constexpr int kRecReserveInitialSec = 120;

int TrackModel::beginRecording(int index, qint64 startFrame, int sampleRate,
                               int channels) {
  if (!isValidIndex(index))
    return -1;

  int clipIdx = -1;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];

    // Crear source nuevo
    AudioSource src;
    src.sampleRate = sampleRate;
    src.channels = channels;
    // Create mipmap immediately so the waveform can render during recording
    src.mipmap = std::make_shared<AudioMipmap>();
    src.mipmap->setLiveParams(channels, sampleRate);
    // Reserva inicial (~2 min): el hilo de volcado crece la toma de forma
    // geométrica y fuera del mutex (writeSamplesAt); nunca en el hilo RT.
    src.samplesVec().reserve(qsizetype(kRecReserveInitialSec) * sampleRate * channels);
    t.sources.append(src);
    const int sourceIdx = t.sources.size() - 1;

    // Crear clip que empieza en startFrame
    Clip c;
    c.sourceIdx = sourceIdx;
    c.timelineStart = startFrame;
    c.sourceOffset = 0;
    c.length = 0;
    c.gain = 1.0f;
    t.clips.append(c);
    clipIdx = t.clips.size() - 1;
    t.recordingClipIdx = clipIdx;

    invalidateFlatCache(t);
    if (!m_recoveryWorker) {
      m_recoveryWorker = new RecoveryWorker(this);
    }
    m_recoveryWorker->queueStart(index, sourceIdx, sampleRate, channels);
  }

  emitRowChanged(index, {DurationRole, HasAudioRole});
  emit clipsChanged(index);
  return clipIdx;
}

void TrackModel::finishRecording(int index) {
  if (!isValidIndex(index))
    return;

  int lastClipIdx = -1;
  {
    QMutexLocker lock(&m_bufMutex);
    lastClipIdx = m_tracks[index].recordingClipIdx;
    m_tracks[index].recordingClipIdx = -1;

    // Build mipmap for the newly recorded source so the waveform
    // renders via the fast mipmap path after recording stops.
    if (lastClipIdx >= 0 && lastClipIdx < m_tracks[index].clips.size()) {
      const Clip &c = m_tracks[index].clips[lastClipIdx];
      if (m_recoveryWorker) {
        m_recoveryWorker->queueStop(index, c.sourceIdx);
      }
      if (c.sourceIdx >= 0 && c.sourceIdx < m_tracks[index].sources.size()) {
        AudioSource &src = m_tracks[index].sources[c.sourceIdx];
        src.isDirty = false;
        if (!src.mipmap) {
          src.mipmap = std::make_shared<AudioMipmap>();
        }
        src.mipmap->loadFromVector(src.samplesVec(), src.channels, src.sampleRate);
      }
      invalidateFlatCache(m_tracks[index]);
    }
    // Un clip grabado antes de clips existentes queda desordenado; el
    // resto del código (y readMixSegment) asume orden por timelineStart.
    std::stable_sort(m_tracks[index].clips.begin(), m_tracks[index].clips.end(),
                     [](const Clip &a, const Clip &b) {
                       return a.timelineStart < b.timelineStart;
                     });
  }

  emit trackPeaksUpdated(index);
  // Emite clipsChanged para que la UI refresque el snapshot (clipsOf) con
  // el endSec final del clip que se estaba grabando. Sin esto, el delegate
  // sigue con el modelData de cuando el clip se creó (length=0) y queda
  // invisible al desactivarse el modo "en vivo".
  emit clipsChanged(index);
  emitRowChanged(index, {DurationRole, HasAudioRole});
}

// Capacidad a la que crecer una toma en grabación: +50 % (mínimo +5 min).
static qsizetype recGrowCapacity(qsizetype cap, qsizetype need, int sampleRate,
                                 int channels) {
  const qsizetype minStep = qsizetype(300) * sampleRate * channels;
  return std::max(need, cap + std::max(cap / 2, minStep));
}

// Se llama desde el hilo de volcado de AudioEngine (NUNCA desde el callback de
// audio). Extiende el clip en grabación con los samples dados, colocados en
// startFrame (línea de tiempo absoluta). Si startFrame va por delante del
// final del clip (bloques descartados por overflow, o un seek), el hueco se
// rellena con silencio. Cuando la reserva se agota, la toma se copia a un
// buffer mayor FUERA del mutex y se intercambia bajo él, para no bloquear
// al GUI ni al hilo de audio durante la copia (que crece con la toma).
void TrackModel::writeSamplesAt(int index, qint64 startFrame,
                                const float *interleaved, int nFrames,
                                int sampleRate, int channels) {
  Q_UNUSED(sampleRate);
  if (!interleaved || nFrames <= 0 || channels <= 0)
    return;

  for (int attempt = 0; attempt < 3; ++attempt) {
    // Crecimiento pendiente (se hace fuera del lock)
    std::shared_ptr<QVector<float>> growFrom;
    qsizetype growCopy = 0;
    qsizetype growCap = 0;
    // Actualización del mipmap (fuera del lock: su mutex lo toma el GUI)
    std::shared_ptr<AudioMipmap> mip;
    std::shared_ptr<QVector<float>> owner;
    const float *base = nullptr;
    qsizetype totalFloats = 0;

    {
      QMutexLocker lock(&m_bufMutex);
      if (!isValidIndex(index))
        return;
      Track &t = m_tracks[index];
      // Si la grabación no está activa (o ya finalizó), descartar.
      if (t.recordingClipIdx < 0 || t.recordingClipIdx >= t.clips.size())
        return;
      Clip &c = t.clips[t.recordingClipIdx];
      if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
        return;
      AudioSource &src = t.sources[c.sourceIdx];
      if (src.isMmapped() || src.channels != channels)
        return;

      // startFrame debería coincidir con la continuación del clip
      // (timelineStart + length). Si va por delante, rellenar con ceros.
      const qint64 expectedNext = c.timelineStart + c.length;
      const qint64 gap = startFrame > expectedNext ? startFrame - expectedNext : 0;

      QVector<float> &vec = src.samplesVec();
      const qsizetype old = vec.size();
      const qsizetype need = old + qsizetype(gap + nFrames) * channels;

      if (need > vec.capacity() || !vec.isDetached()) {
        const qsizetype newCap =
            recGrowCapacity(vec.capacity(), need, src.sampleRate, channels);
        if (attempt < 2) {
          growFrom = src.samples;
          growCopy = old;
          growCap = newCap;
        } else {
          vec.reserve(newCap);   // último recurso: crecer bajo el lock
        }
      }

      if (!growFrom) {
        vec.resize(need);   // dentro de la capacidad: sin realloc; ceros en el hueco
        std::memcpy(vec.data() + old + qsizetype(gap) * channels, interleaved,
                    sizeof(float) * size_t(nFrames) * size_t(channels));
        c.length += gap + nFrames;

        if (m_recoveryWorker) {
          if (gap > 0)
            m_recoveryWorker->queueWrite(index, c.sourceIdx,
                                         vec.constData() + old,
                                         int(gap * channels));
          m_recoveryWorker->queueWrite(index, c.sourceIdx, interleaved,
                                       nFrames * channels);
        }

        // Peaks incrementales solo en el nuevo rango.
        const qint64 newFrameCountInSrc = need / channels;
        updateSourcePeaksInRange(src, old / channels, newFrameCountInSrc);

        invalidateFlatCache(t);

        mip = src.mipmap;
        owner = src.samples;
        base = vec.constData();
        totalFloats = need;
      }
    }

    if (growFrom) {
      // Copia del contenido actual a un buffer mayor, sin el mutex: este
      // hilo es el único que añade samples a la toma.
      auto nv = std::make_shared<QVector<float>>();
      nv->reserve(growCap);
      nv->resize(growCopy);
      if (growCopy > 0)
        std::memcpy(nv->data(), growFrom->constData(), size_t(growCopy) * sizeof(float));
      QMutexLocker lock(&m_bufMutex);
      if (isValidIndex(index)) {
        Track &t = m_tracks[index];
        if (t.recordingClipIdx >= 0 && t.recordingClipIdx < t.clips.size()) {
          const Clip &c = t.clips[t.recordingClipIdx];
          if (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size()) {
            AudioSource &src = t.sources[c.sourceIdx];
            // Solo si nadie tocó la toma mientras copìiábamos.
            if (src.samples == growFrom && growFrom->size() == growCopy) {
              src.samples = std::move(nv);
              invalidateFlatCache(t);
            }
          }
        }
      }
      continue;   // reintentar el append con la nueva capacidad
    }

    // El mipmap apunta al buffer de la toma (sin segunda copia); owner lo
    // mantiene vivo si la toma se muda a un buffer mayor.
    if (mip && base)
      mip->appendLive(base, totalFloats, std::move(owner));
    break;
  }

  // NO emitir señales de modelo aquí (hilo de volcado): AudioEngine::
  // onUpdateTimer llama a flushLiveRecordingUpdates() en el hilo GUI.
  m_liveRecDirty.store(true, std::memory_order_release);
}

// Hilo de volcado, al terminar la toma: recorta la reserva sobrante (hasta
// +50 %) copiando fuera del mutex, para no retener memoria tras grabar.
void TrackModel::compactRecording(int index) {
  std::shared_ptr<QVector<float>> from;
  qsizetype size = 0;
  {
    QMutexLocker lock(&m_bufMutex);
    if (!isValidIndex(index))
      return;
    const Track &t = m_tracks[index];
    if (t.recordingClipIdx < 0 || t.recordingClipIdx >= t.clips.size())
      return;
    const Clip &c = t.clips[t.recordingClipIdx];
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      return;
    const AudioSource &src = t.sources[c.sourceIdx];
    if (!src.samples || src.isMmapped())
      return;
    size = src.samples->size();
    const qsizetype waste = src.samples->capacity() - size;
    // Menos de ~16 MB sin usar: no compensa la copia.
    if (waste * qsizetype(sizeof(float)) < (qsizetype(16) << 20))
      return;
    from = src.samples;
  }
  auto nv = std::make_shared<QVector<float>>();
  nv->reserve(size);
  nv->resize(size);
  if (size > 0)
    std::memcpy(nv->data(), from->constData(), size_t(size) * sizeof(float));
  std::shared_ptr<AudioMipmap> mip;
  {
    QMutexLocker lock(&m_bufMutex);
    if (!isValidIndex(index))
      return;
    Track &t = m_tracks[index];
    if (t.recordingClipIdx < 0 || t.recordingClipIdx >= t.clips.size())
      return;
    const Clip &c = t.clips[t.recordingClipIdx];
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      return;
    AudioSource &src = t.sources[c.sourceIdx];
    if (src.samples != from || from->size() != size)
      return;
    src.samples = nv;
    invalidateFlatCache(t);
    mip = src.mipmap;
  }
  if (mip)
    mip->appendLive(nv->constData(), size, nv);
}

void TrackModel::flushLiveRecordingUpdates() {
  if (!m_liveRecDirty.exchange(false, std::memory_order_acq_rel))
    return;
  QVector<int> recIdx;
  {
    QMutexLocker lock(&m_bufMutex);
    for (int i = 0; i < m_tracks.size(); ++i)
      if (m_tracks[i].recordingClipIdx >= 0)
        recIdx.append(i);
  }
  for (int i : recIdx) {
    emit trackPeaksUpdated(i);
    emitRowChanged(i, {DurationRole, HasAudioRole});
  }
}

// ============================================================================
//  Clear region (silenciar)
// ============================================================================
void TrackModel::clearRegion(int index, double startSec, double endSec) {
  if (endSec <= startSec)
    return;

  if (index < 0) {
    for (int i = 0; i < m_tracks.size(); ++i) {
      if (m_tracks[i].muted)
        continue;
      clearRegion(i, startSec, endSec);
    }
    return;
  }
  if (!isValidIndex(index))
    return;

  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];
    if (t.clips.isEmpty() || t.sources.isEmpty())
      return;

    const int sr = t.sources.first().sampleRate;
    const qint64 startFrame = qint64(startSec * sr);
    const qint64 endFrame = qint64(endSec * sr);

    // Para cada clip que se solape con [startFrame, endFrame), poner a 0
    // los samples en su rango de source correspondiente.
    for (auto &c : t.clips) {
      const qint64 clipStart = c.timelineStart;
      const qint64 clipEnd = c.timelineStart + c.length;
      const qint64 ovStart = std::max(clipStart, startFrame);
      const qint64 ovEnd = std::min(clipEnd, endFrame);
      if (ovEnd <= ovStart)
        continue;

      // Mapear a coordenadas del source.
      const qint64 srcFrom = c.sourceOffset + (ovStart - clipStart);
      const qint64 srcTo = c.sourceOffset + (ovEnd - clipStart);

      if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
        continue;
      AudioSource &src = t.sources[c.sourceIdx];

      const qint64 fromIdx = srcFrom * src.channels;
      const qint64 toIdx = srcTo * src.channels;
      if (toIdx > src.samplesSize())
        continue;

      detachSamples(src, index);
      float *sData = src.samplesData();
      if (sData) {
        std::fill(sData + fromIdx, sData + toIdx, 0.0f);
      }

      updateSourcePeaksInRange(src, srcFrom, srcTo);
      // Rebuild mipmap for modified source
      if (src.mipmap) {
        loadSourceMipmap(src);
      }
      src.isDirty = true;
    }
    invalidateFlatCache(t);
  }

  emitRowChanged(index, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(index);
}

// ============================================================================
//  Split, delete region, listar clips (Ronda 2)
// ============================================================================

// La envolvente usa x = segundos desde el inicio del clip. Cuando el borde
// izquierdo del clip se desplaza d frames dentro del source (sourceOffset/
// timelineStart += d), los nodos deben moverse -d/sr para seguir alineados con
// el mismo audio. Los nodos que quedan antes del nuevo inicio se descartan.
static void shiftClipEnvelope(TrackModel::Clip &c, qint64 deltaFrames, int sr) {
  if (deltaFrames == 0 || c.envelope.isEmpty())
    return;
  const double ds = double(deltaFrames) / double(sr > 0 ? sr : 48000);
  QVector<QPointF> env;
  env.reserve(c.envelope.size());
  for (QPointF p : c.envelope) {
    p.rx() -= ds;
    if (p.x() >= 0.0)
      env.append(p);
  }
  c.envelope = std::move(env);
}

void TrackModel::splitClipsAt(int index, double atSec) {
  if (atSec < 0)
    return;

  if (index < 0) {
    for (int i = 0; i < m_tracks.size(); ++i)
      splitClipsAt(i, atSec);
    return;
  }
  if (!isValidIndex(index))
    return;

  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];
    if (t.sources.isEmpty())
      return;
    const int sr = t.sources.first().sampleRate;
    const qint64 atFrame = std::llround(atSec * sr);
    splitClipsAtLocked(index, atFrame);
  }

  emit clipsChanged(index);
  emitRowChanged(index, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(index);
}

void TrackModel::splitClipsAtLocked(int index, qint64 atFrame) {
  if (!isValidIndex(index))
    return;

  Track &t = m_tracks[index];
  bool splitAny = false;

  // Buscar un clip que contenga estrictamente atFrame. No partimos en
  // los bordes (sería generar un clip de longitud 0).
  QVector<Clip> newClips;
  newClips.reserve(t.clips.size() + 1);
  for (const auto &c : t.clips) {
    const qint64 clipStart = c.timelineStart;
    const qint64 clipEnd = c.timelineStart + c.length;
    if (atFrame > clipStart && atFrame < clipEnd) {
      const qint64 firstLen = atFrame - clipStart;
      Clip a = c;
      a.length = firstLen;
      a.fadeOutLen = 0;
      // Clampar fadeIn si excede la nueva longitud
      if (a.fadeInLen > a.length)
        a.fadeInLen = a.length;

      Clip b = c;
      b.timelineStart = atFrame;
      b.sourceOffset = c.sourceOffset + firstLen;
      b.length = c.length - firstLen;
      b.fadeInLen = 0;
      // Clampar fadeOut si excede la nueva longitud
      if (b.fadeOutLen > b.length)
        b.fadeOutLen = b.length;

      // ── Dividir nodos del envelope ──────────────────────────────
      // El envelope usa coordenadas x = segundos desde inicio del clip.
      // El punto de corte en segundos relativos al clip original:
      const int sr = (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                         ? t.sources[c.sourceIdx].sampleRate
                         : 48000;
      const double splitSec = double(firstLen) / sr;

      a.envelope.clear();
      b.envelope.clear();
      for (const auto &node : c.envelope) {
        if (node.x() <= splitSec) {
          // Nodo pertenece al clip izquierdo (a)
          a.envelope.append(node);
        }
        if (node.x() >= splitSec) {
          // Nodo pertenece al clip derecho (b), restar el offset
          b.envelope.append(QPointF(node.x() - splitSec, node.y()));
        }
      }

      newClips.append(a);
      newClips.append(b);
      splitAny = true;
    } else {
      newClips.append(c);
    }
  }

  if (splitAny) {
    // Si había recordingClipIdx, recalcularlo: el nuevo clip que
    // contiene el final actual de la grabación es el "activo".
    int newRecIdx = -1;
    if (t.recordingClipIdx >= 0 && t.recordingClipIdx < t.clips.size()) {
      const Clip &oldRec = t.clips[t.recordingClipIdx];
      const qint64 oldEnd = oldRec.timelineStart + oldRec.length;
      for (int i = 0; i < newClips.size(); ++i) {
        const Clip &nc = newClips[i];
        if (oldEnd >= nc.timelineStart &&
            oldEnd <= nc.timelineStart + nc.length) {
          newRecIdx = i;
          break;
        }
      }
    }
    t.clips = newClips;
    t.recordingClipIdx = newRecIdx;
    invalidateFlatCache(t);
  }
}

qint64 TrackModel::deleteRegion(int index, double startSec, double endSec) {
  if (endSec <= startSec)
    return 0;

  // Global: aplicar a todas las pistas no muteadas.
  if (index < 0) {
    qint64 maxRemoved = 0;
    for (int i = 0; i < m_tracks.size(); ++i) {
      if (m_tracks[i].muted)
        continue;
      maxRemoved = std::max(maxRemoved, deleteRegion(i, startSec, endSec));
    }
    return maxRemoved;
  }
  if (!isValidIndex(index))
    return 0;

  qint64 removedFrames = 0;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];
    if (t.clips.isEmpty() || t.sources.isEmpty())
      return 0;

    const int sr = t.sources.first().sampleRate;
    const qint64 startFrame = qint64(startSec * sr);
    const qint64 endFrame = qint64(endSec * sr);
    if (endFrame <= startFrame)
      return 0;
    removedFrames = endFrame - startFrame;

    QVector<Clip> out;
    out.reserve(t.clips.size());
    auto srcRateOf = [&t, sr](const Clip &c) {
      return (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                 ? t.sources[c.sourceIdx].sampleRate : sr;
    };

    for (const auto &c : t.clips) {
      const qint64 cStart = c.timelineStart;
      const qint64 cEnd = c.timelineStart + c.length;

      if (cEnd <= startFrame) {
        // Clip completamente antes de la región: no tocar.
        out.append(c);
      } else if (cStart >= endFrame) {
        // Clip completamente después: desplazar hacia atrás.
        Clip nc = c;
        nc.timelineStart = cStart - removedFrames;
        out.append(nc);
      } else if (cStart >= startFrame && cEnd <= endFrame) {
        // Clip totalmente contenido: eliminar.
        // No lo añadimos.
      } else if (cStart < startFrame && cEnd > endFrame) {
        // Clip cubre toda la región: partirlo en dos alrededor del hueco,
        // y el segundo se pega al final del primero (cerrando la brecha).
        Clip a = c;
        a.length = startFrame - cStart;

        Clip b = c;
        // El segundo arranca en startFrame (posición de línea después
        // de cerrar brecha) y apunta al source a partir del punto
        // correspondiente a endFrame.
        b.timelineStart = startFrame;
        b.sourceOffset = c.sourceOffset + (endFrame - cStart);
        b.length = cEnd - endFrame;
        shiftClipEnvelope(b, endFrame - cStart, srcRateOf(c));

        out.append(a);
        out.append(b);
      } else if (cStart < startFrame && cEnd <= endFrame) {
        // El clip se solapa por la izquierda: recortar.
        Clip a = c;
        a.length = startFrame - cStart;
        out.append(a);
      } else if (cStart >= startFrame && cEnd > endFrame) {
        // El clip se solapa por la derecha: recortar y desplazar.
        Clip b = c;
        b.sourceOffset = c.sourceOffset + (endFrame - cStart);
        b.length = cEnd - endFrame;
        b.timelineStart = startFrame;
        shiftClipEnvelope(b, endFrame - cStart, srcRateOf(c));
        out.append(b);
      }
    }

    // Recalcular recordingClipIdx: el clip "activo" es el que tenga el
    // mismo source que el que teníamos en grabación, si aún existe.
    int newRecIdx = -1;
    if (t.recordingClipIdx >= 0 && t.recordingClipIdx < t.clips.size()) {
      const int oldSrcIdx = t.clips[t.recordingClipIdx].sourceIdx;
      for (int i = 0; i < out.size(); ++i) {
        if (out[i].sourceIdx == oldSrcIdx) {
          newRecIdx = i;
          break;
        }
      }
    }
    t.clips = out;
    t.recordingClipIdx = newRecIdx;
    invalidateFlatCache(t);
  }

  emit clipsChanged(index);
  emitRowChanged(index, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(index);
  return removedFrames;
}

QVariantList TrackModel::clipsOf(int index) const {
  QVariantList out;
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return out;
  const Track &t = m_tracks[index];
  if (t.sources.isEmpty())
    return out;
  const double sr = double(t.sources.first().sampleRate);
  for (int i = 0; i < t.clips.size(); ++i) {
    const Clip &c = t.clips[i];
    QVariantMap m;
    m["clipIndex"] = i;
    m["sourceIdx"] = c.sourceIdx;
    m["name"] = (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                    ? t.sources[c.sourceIdx].name
                    : QString();
    m["startSec"] = double(c.timelineStart) / sr;
    m["endSec"] = double(c.timelineStart + c.length) / sr;
    m["lengthSec"] = double(c.length) / sr;
    m["sourceOffsetSec"] = double(c.sourceOffset) / sr;
    m["fadeInSec"] = double(c.fadeInLen) / sr;
    m["fadeOutSec"] = double(c.fadeOutLen) / sr;
    m["gain"] = c.gain;
    m["muted"] = c.muted;
    QVariantList envList;
    for (const QPointF &pt : c.envelope) {
      QVariantMap node;
      node["x"] = pt.x();
      node["y"] = pt.y();
      envList.append(node);
    }
    m["envelope"] = envList;
    // Valores raw en frames para posicionamiento preciso en QML
    m["startFrame"] = qlonglong(c.timelineStart);
    m["lengthFrame"] = qlonglong(c.length);
    m["sampleRate"] = int(sr);
    out.append(m);
  }
  return out;
}

QVariantList TrackModel::clipPeaks(int trackIndex, int clipIndex,
                                   int pixelWidth) const {
  QVariantList out;
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return out;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return out;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return out;
  const AudioSource &src = t.sources[c.sourceIdx];
  if (c.length <= 0)
    return out;

  const int ch = src.channels;
  const qint64 totalSrcFrames = ch > 0 ? qint64(src.samplesSize()) / ch : 0;
  const qint64 clipStart = c.sourceOffset;
  const qint64 clipEnd = c.sourceOffset + c.length;

  // Resolución adaptativa: si el caller indica un pixelWidth, generar
  // exactamente esa cantidad de peaks (1 peak por píxel) para que la
  // onda sea nítida a cualquier nivel de zoom.
  // Si pixelWidth <= 0, usar la resolución estándar (PEAK_WINDOW_FRAMES).
  int numBins;
  qint64 framesPerBin;

  if (pixelWidth > 0 && pixelWidth > int((c.length + PEAK_WINDOW_FRAMES - 1) /
                                         PEAK_WINDOW_FRAMES)) {
    // Zoom alto: más píxeles que peaks estándar → subdividir.
    // Limitar a 4000 bins máximo para evitar lag en clips muy largos.
    numBins = std::min(pixelWidth, 12000);
    framesPerBin = std::max<qint64>(1, c.length / numBins);
  } else {
    // Zoom normal o bajo: usar ventanas estándar
    numBins = int((c.length + PEAK_WINDOW_FRAMES - 1) / PEAK_WINDOW_FRAMES);
    framesPerBin = PEAK_WINDOW_FRAMES;
  }

  // Aumentar el límite a 24000 para soportar Adaptive Waveform con alta
  // nitidez.
  numBins = std::min(numBins, 24000);

  out.reserve(numBins);

  const float *sData = src.samplesConstData();

  for (int w = 0; w < numBins; ++w) {
    const qint64 wStart = clipStart + qint64(w) * c.length / numBins;
    const qint64 wEnd = clipStart + qint64(w + 1) * c.length / numBins;
    const qint64 safeEnd = std::min(wEnd, std::min(clipEnd, totalSrcFrames));

    // Si estamos en resolución estándar y la ventana está alineada con
    // la rejilla del source, reutilizar la peak pre-calculada.
    if (framesPerBin == PEAK_WINDOW_FRAMES &&
        (wStart % PEAK_WINDOW_FRAMES) == 0 &&
        (safeEnd - wStart) == PEAK_WINDOW_FRAMES) {
      const qint64 srcWin = wStart / PEAK_WINDOW_FRAMES;
      if (srcWin >= 0 && srcWin < src.peaks.size()) {
        out.append(src.peaks[srcWin]);
        continue;
      }
    }
    // Calcular peak desde samples crudos.
    float peak = 0.0f;
    for (qint64 f = wStart; f < safeEnd; ++f) {
      for (int ci = 0; ci < ch; ++ci) {
        const float v = std::abs(sData[f * ch + ci]);
        if (v > peak)
          peak = v;
      }
    }
    out.append(peak);
  }
  return out;
}

QVariantList TrackModel::clipPeaksVisible(int trackIndex, int clipIndex,
                                          double fracStart, double fracEnd,
                                          int pixelWidth) const {
  QVariantList out;
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return out;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return out;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return out;
  const AudioSource &src = t.sources[c.sourceIdx];
  if (c.length <= 0 || pixelWidth <= 0)
    return out;

  fracStart = std::max(0.0, std::min(1.0, fracStart));
  fracEnd = std::max(fracStart, std::min(1.0, fracEnd));
  if (fracEnd <= fracStart)
    return out;

  const int ch = src.channels;
  const qint64 totalSrcFrames = ch > 0 ? qint64(src.samplesSize()) / ch : 0;
  const qint64 clipStart = c.sourceOffset;

  // Rango de frames visible dentro del clip
  const qint64 visStart = clipStart + qint64(fracStart * c.length);
  const qint64 visEnd = clipStart + qint64(fracEnd * c.length);
  const qint64 visLen = visEnd - visStart;
  if (visLen <= 0)
    return out;

  // Resolución adaptativa: limitamos a 24000 peaks para evitar saturar el bus
  // QML/C++, pero permitiendo mucha más nitidez que los 12k originales.
  const int numBins = std::min(pixelWidth, 24000);
  out.reserve(numBins);

  // Frames por bin — determina si podemos usar el cache de peaks.
  const qint64 framesPerBin = visLen / numBins;
  const bool usePeakCache =
      (framesPerBin >= PEAK_WINDOW_FRAMES) && !src.peaks.isEmpty();

  const float *sData = src.samplesConstData();

  for (int w = 0; w < numBins; ++w) {
    const qint64 wStart = visStart + qint64(w) * visLen / numBins;
    const qint64 wEnd = visStart + qint64(w + 1) * visLen / numBins;
    const qint64 safeEnd = std::min(wEnd, totalSrcFrames);

    float peak = 0.0f;

    if (usePeakCache) {
      // Usar las peaks pre-calculadas: tomar el max de las ventanas
      // que caen dentro de este bin.
      const qint64 firstWin = wStart / PEAK_WINDOW_FRAMES;
      const qint64 lastWin =
          (safeEnd > 0) ? (safeEnd - 1) / PEAK_WINDOW_FRAMES : firstWin;
      for (qint64 pw = firstWin; pw <= lastWin && pw < src.peaks.size(); ++pw) {
        if (src.peaks[pw] > peak)
          peak = src.peaks[pw];
      }
    } else {
      // Zoom alto o cache vacío: iterar samples crudos.
      for (qint64 f = wStart; f < safeEnd; ++f) {
        for (int ci = 0; ci < ch; ++ci) {
          const float v = std::abs(sData[f * ch + ci]);
          if (v > peak)
            peak = v;
        }
      }
    }

    // Aplicar rampa de fade in/out al valor del peak para que
    // la onda refleje visualmente los fades.
    if (c.fadeInLen > 0 || c.fadeOutLen > 0) {
      // Posición central del bin relativa al inicio del clip
      const qint64 binMid = ((wStart + wEnd) / 2) - clipStart;
      float fadeGain = 1.0f;
      if (c.fadeInLen > 0 && binMid < c.fadeInLen) {
        fadeGain = float(binMid + 1) / float(c.fadeInLen);
      }
      if (c.fadeOutLen > 0 && binMid >= (c.length - c.fadeOutLen)) {
        const float g = float(c.length - binMid) / float(c.fadeOutLen);
        fadeGain = std::min(fadeGain, g);
      }
      peak *= std::max(0.0f, std::min(1.0f, fadeGain));
    }
    out.append(peak);
  }
  return out;
}
QVariantList TrackModel::clipPeaksLive(int trackIndex, int clipIndex,
                                       double secPerPixel) const {
  QVariantList out;
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return out;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return out;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return out;
  const AudioSource &src = t.sources[c.sourceIdx];
  if (c.length <= 0 || secPerPixel <= 0)
    return out;

  const int ch = src.channels;
  const qint64 totalSrcFrames = ch > 0 ? qint64(src.samplesSize()) / ch : 0;
  const qint64 clipStart = c.sourceOffset;
  const qint64 clipEnd = clipStart + c.length;

  const double framesPerBin = secPerPixel * src.sampleRate;
  if (framesPerBin < 1.0)
    return out;

  const int numBins = qCeil(c.length / framesPerBin);
  out.reserve(numBins);

  const float *sData = src.samplesConstData();

  for (int w = 0; w < numBins; ++w) {
    const qint64 wStart = clipStart + qint64(w * framesPerBin);
    const qint64 wEnd = clipStart + qint64((w + 1) * framesPerBin);
    const qint64 safeEnd = std::min(wEnd, std::min(clipEnd, totalSrcFrames));

    float peak = 0.0f;
    for (qint64 f = wStart; f < safeEnd; ++f) {
      for (int ci = 0; ci < ch; ++ci) {
        const float v = std::abs(sData[f * ch + ci]);
        if (v > peak)
          peak = v;
      }
    }
    out.append(peak);
  }
  return out;
}

QVariantMap TrackModel::clipSnapshot(int trackIndex, int clipIndex) const {
  QVariantMap m;
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return m;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return m;
  const Clip &c = t.clips[clipIndex];
  const double sr =
      t.sources.isEmpty() ? 48000.0 : double(t.sources.first().sampleRate);
  m["sourceIdx"] = c.sourceIdx;
  m["name"] = (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                  ? t.sources[c.sourceIdx].name
                  : QString();
  m["timelineStart"] = qint64(c.timelineStart);
  m["sourceOffset"] = qint64(c.sourceOffset);
  m["length"] = qint64(c.length);
  m["fadeInLen"] = qint64(c.fadeInLen);
  m["fadeOutLen"] = qint64(c.fadeOutLen);
  m["startSec"] = double(c.timelineStart) / sr;
  m["sourceOffsetSec"] = double(c.sourceOffset) / sr;
  m["lengthSec"] = double(c.length) / sr;
  m["fadeInSec"] = double(c.fadeInLen) / sr;
  m["fadeOutSec"] = double(c.fadeOutLen) / sr;
  m["gain"] = c.gain;
  m["muted"] = c.muted;
  QVariantList envList;
  for (const QPointF &pt : c.envelope) {
    QVariantMap node;
    node["x"] = pt.x();
    node["y"] = pt.y();
    envList.append(node);
  }
  m["envelope"] = envList;
  return m;
}

QVariantList TrackModel::removeClips(int trackIndex,
                                     const QVariantList &clipIndices,
                                     bool rippleClose) {
  QVariantList removed;
  if (!isValidIndex(trackIndex))
    return removed;

  // Ordenar índices descendentemente para poder borrar sin desplazar.
  QList<int> indices;
  indices.reserve(clipIndices.size());
  for (const QVariant &v : clipIndices)
    indices.append(v.toInt());
  std::sort(indices.begin(), indices.end(), std::greater<int>());

  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    const double sr =
        t.sources.isEmpty() ? 48000.0 : double(t.sources.first().sampleRate);

    for (int i : indices) {
      if (i < 0 || i >= t.clips.size())
        continue;
      const Clip &c = t.clips[i];
      QVariantMap m;
      m["sourceIdx"] = c.sourceIdx;
      m["timelineStart"] = qint64(c.timelineStart);
      m["sourceOffset"] = qint64(c.sourceOffset);
      m["length"] = qint64(c.length);
      m["startSec"] = double(c.timelineStart) / sr;
      m["sourceOffsetSec"] = double(c.sourceOffset) / sr;
      m["lengthSec"] = double(c.length) / sr;
      removed.prepend(m); // mantener orden "como eran"

      // Ripple edit: desplazar los clips posteriores (mayor timelineStart)
      // hacia atrás por la longitud del clip que borramos, para cerrar
      // el hueco que deja.
      if (rippleClose) {
        const qint64 gapLen = c.length;
        const qint64 fromFrame = c.timelineStart;
        for (int j = 0; j < t.clips.size(); ++j) {
          if (j == i)
            continue;
          if (t.clips[j].timelineStart >= fromFrame) {
            t.clips[j].timelineStart -= gapLen;
            if (t.clips[j].timelineStart < 0)
              t.clips[j].timelineStart = 0;
          }
        }
      }

      // Actualizar recordingClipIdx si lo borramos
      if (t.recordingClipIdx == i)
        t.recordingClipIdx = -1;
      else if (t.recordingClipIdx > i)
        t.recordingClipIdx--;

      t.clips.remove(i);
    }
    // Reordenar por seguridad (en ripple puede haber colisiones
    // si clips quedaron en el mismo timelineStart; el sort es estable).
    if (rippleClose) {
      std::sort(t.clips.begin(), t.clips.end(),
                [](const Clip &a, const Clip &b) {
                  return a.timelineStart < b.timelineStart;
                });
    }
    invalidateFlatCache(t);
  }

  emit clipsChanged(trackIndex);
  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(trackIndex);
  return removed;
}

void TrackModel::insertClipSnapshots(int trackIndex,
                                     const QVariantList &snapshots,
                                     bool ripple) {
  if (!isValidIndex(trackIndex) || snapshots.isEmpty())
    return;

  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];

    // Calcular el rango temporal de los snapshots a insertar para saber cuánto
    // desplazar.
    qint64 earliest = std::numeric_limits<qint64>::max();
    qint64 latest = 0;
    for (const QVariant &v : snapshots) {
      const QVariantMap m = v.toMap();
      const qint64 start = m.value("timelineStart", 0).toLongLong();
      const qint64 len = m.value("length", 0).toLongLong();
      if (start < earliest)
        earliest = start;
      if (start + len > latest)
        latest = start + len;
    }
    const qint64 totalLen = latest - earliest;

    if (ripple && totalLen > 0) {
      // 1. Partir clips existentes en el punto de inserción (earliest)
      splitClipsAtLocked(trackIndex, earliest);
      // 2. Desplazar hacia la derecha todos los clips que empiezan en earliest
      // o después
      for (auto &clip : t.clips) {
        if (clip.timelineStart >= earliest) {
          clip.timelineStart += totalLen;
        }
      }
    }

    for (const QVariant &v : snapshots) {
      const QVariantMap m = v.toMap();
      Clip c;
      c.sourceIdx = m.value("sourceIdx", -1).toInt();
      c.timelineStart = m.value("timelineStart", 0).toLongLong();
      c.sourceOffset = m.value("sourceOffset", 0).toLongLong();
      c.length = m.value("length", 0).toLongLong();
      c.fadeInLen = m.value("fadeInLen", 0).toLongLong();
      c.fadeOutLen = m.value("fadeOutLen", 0).toLongLong();
      c.gain = m.value("gain", 1.0f).toFloat();
      // clipSnapshot guarda "muted": sin esto todo undo basado en snapshots
      // des-silenciaba los clips.
      c.muted = m.value("muted", false).toBool();
      const QVariantList envList = m.value("envelope").toList();
      for (const QVariant &v : envList) {
        const QVariantMap node = v.toMap();
        c.envelope.append(QPointF(node["x"].toDouble(), node["y"].toDouble()));
      }
      if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
        continue;
      if (c.length <= 0)
        continue;
      t.clips.append(c);
    }
    // Reordenar por timelineStart.
    std::sort(t.clips.begin(), t.clips.end(), [](const Clip &a, const Clip &b) {
      return a.timelineStart < b.timelineStart;
    });
    invalidateFlatCache(t);
  }

  emit clipsChanged(trackIndex);
  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(trackIndex);
}

QVariantList TrackModel::moveClips(int srcTrackIndex,
                                   const QVariantList &clipIndices,
                                   double deltaSec, int dstTrackIndex) {
  QVariantList result;
  if (!isValidIndex(srcTrackIndex) || clipIndices.isEmpty())
    return result;
  if (dstTrackIndex < 0)
    dstTrackIndex = srcTrackIndex;
  if (!isValidIndex(dstTrackIndex))
    return result;

  // Early return if no movement
  if (std::abs(deltaSec) < 0.001 && srcTrackIndex == dstTrackIndex) {
    return result;
  }

  const bool sameTrack = (srcTrackIndex == dstTrackIndex);

  // Convertir índices a vector<int> ordenado descendentemente para
  // borrarlos de la pista origen sin desplazar.
  QList<int> indices;
  indices.reserve(clipIndices.size());
  for (const QVariant &v : clipIndices)
    indices.append(v.toInt());
  std::sort(indices.begin(), indices.end(), std::greater<int>());

  struct Extracted {
    int originalSourceIdx;
    qint64 timelineStart;
    qint64 sourceOffset;
    qint64 length;
    qint64 fadeInLen;
    qint64 fadeOutLen;
    float gain;
    bool muted;
    QVector<QPointF> envelope;
  };
  QVector<Extracted> extracted;
  // Guardamos una copia del source completo por clip extraído cuando
  // cambiamos de pista, para "adoptarlo" en la pista destino.
  QVector<AudioSource> srcCopies;

  {
    QMutexLocker lock(&m_bufMutex);
    Track &src = m_tracks[srcTrackIndex];

    for (int i : indices) {
      if (i < 0 || i >= src.clips.size())
        continue;
      const Clip &c = src.clips[i];
      Extracted e;
      e.originalSourceIdx = c.sourceIdx;
      e.timelineStart = c.timelineStart;
      e.sourceOffset = c.sourceOffset;
      e.length = c.length;
      e.fadeInLen = c.fadeInLen;
      e.fadeOutLen = c.fadeOutLen;
      e.gain = c.gain;
      e.muted = c.muted;
      e.envelope = c.envelope;
      extracted.prepend(e); // orden original

      if (!sameTrack && c.sourceIdx >= 0 && c.sourceIdx < src.sources.size()) {
        srcCopies.prepend(src.sources[c.sourceIdx]);
      }

      if (src.recordingClipIdx == i)
        src.recordingClipIdx = -1;
      else if (src.recordingClipIdx > i)
        src.recordingClipIdx--;

      src.clips.remove(i);
    }
    invalidateFlatCache(src);

    // Calcular sample rate del destino; si el destino está vacío,
    // adoptará el del origen.
    Track &dst = m_tracks[dstTrackIndex];
    const int srcSR =
        src.sources.isEmpty() ? 48000 : src.sources.first().sampleRate;
    const int dstSR =
        dst.sources.isEmpty() ? srcSR : dst.sources.first().sampleRate;

    const qint64 deltaFrames = qint64(std::llround(deltaSec * dstSR));

    for (int k = 0; k < extracted.size(); ++k) {
      const Extracted &e = extracted[k];
      Clip c;
      c.timelineStart = std::max<qint64>(0, e.timelineStart + deltaFrames);
      c.sourceOffset = e.sourceOffset;
      c.length = e.length;
      c.fadeInLen = e.fadeInLen;
      c.fadeOutLen = e.fadeOutLen;
      c.gain = e.gain;
      c.muted = e.muted;
      c.envelope = e.envelope;

      if (sameTrack) {
        c.sourceIdx = e.originalSourceIdx;
      } else {
        // Añadir el source al destino y rebindear sourceIdx.
        dst.sources.append(srcCopies[k]);
        c.sourceIdx = dst.sources.size() - 1;
      }
      dst.clips.append(c);
    }

    // Reordenar por timelineStart para mantener invariante.
    std::sort(dst.clips.begin(), dst.clips.end(),
              [](const Clip &a, const Clip &b) {
                return a.timelineStart < b.timelineStart;
              });

    // Crossfade automático: solo ajustar fades si hay solapamiento real.
    // Si no hay solapamiento, PRESERVAR los fades manuales del usuario.
    for (int i = 0; i < dst.clips.size(); ++i) {
      Clip &clip = dst.clips[i];

      // Verificar solapamiento con el clip anterior (para fadeIn)
      if (i > 0) {
        const Clip &prev = dst.clips[i - 1];
        const qint64 prevEnd = prev.timelineStart + prev.length;
        if (prevEnd > clip.timelineStart) {
          const qint64 overlap = prevEnd - clip.timelineStart;
          clip.fadeInLen = overlap;
          if (clip.fadeInLen + clip.fadeOutLen > clip.length)
            clip.fadeInLen = clip.length - clip.fadeOutLen;
        }
        // Si no hay solapamiento: NO tocar fadeInLen (preservar fade manual)
      }

      // Verificar solapamiento con el clip siguiente (para fadeOut)
      if (i < dst.clips.size() - 1) {
        const Clip &next = dst.clips[i + 1];
        const qint64 clipEnd = clip.timelineStart + clip.length;
        if (clipEnd > next.timelineStart) {
          const qint64 overlap = clipEnd - next.timelineStart;
          clip.fadeOutLen = overlap;
          if (clip.fadeInLen + clip.fadeOutLen > clip.length)
            clip.fadeOutLen = clip.length - clip.fadeInLen;
        }
        // Si no hay solapamiento: NO tocar fadeOutLen (preservar fade manual)
      }
    }

    invalidateFlatCache(dst);

    // Localizar los nuevos índices de los clips movidos en dst para
    // que la UI pueda re-seleccionarlos.
    for (const Extracted &e : extracted) {
      const qint64 target = std::max<qint64>(0, e.timelineStart + deltaFrames);
      for (int i = 0; i < dst.clips.size(); ++i) {
        if (dst.clips[i].timelineStart == target &&
            dst.clips[i].length == e.length &&
            dst.clips[i].sourceOffset == e.sourceOffset) {
          result.append(i);
          break;
        }
      }
    }
  }

  emit clipsChanged(srcTrackIndex);
  if (!sameTrack)
    emit clipsChanged(dstTrackIndex);
  emitRowChanged(srcTrackIndex, {DurationRole, HasAudioRole});
  if (!sameTrack)
    emitRowChanged(dstTrackIndex, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(srcTrackIndex);
  if (!sameTrack)
    emit trackPeaksUpdated(dstTrackIndex);
  return result;
}

bool TrackModel::trimClip(int trackIndex, int clipIndex, double deltaStartSec,
                          double deltaEndSec, bool live) {
  if (!isValidIndex(trackIndex))
    return false;

  bool changed = false;
  double newStartSec = 0.0;
  double newLengthSec = 0.0;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex < 0 || clipIndex >= t.clips.size())
      return false;

    Clip &c = t.clips[clipIndex];
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      return false;
    const AudioSource &src = t.sources[c.sourceIdx];

    const int sr = src.sampleRate > 0 ? src.sampleRate : 48000;
    const qint64 totalFrames =
        src.channels > 0 ? src.samplesSize() / src.channels : 0;

    qint64 deltaStartFrames = qint64(std::llround(deltaStartSec * sr));
    qint64 deltaEndFrames = qint64(std::llround(deltaEndSec * sr));

    if (deltaStartFrames != 0) {
      // Si acortamos (delta > 0), el offset aumenta y la longitud disminuye.
      // Si alargamos (delta < 0), el offset disminuye y la longitud aumenta.
      qint64 newOffset = c.sourceOffset + deltaStartFrames;
      if (newOffset < 0) {
        deltaStartFrames -= newOffset; // clamp para no ir antes de 0
        newOffset = 0;
      }

      qint64 newLength = c.length - deltaStartFrames;
      if (newLength < 1) {
        deltaStartFrames += (newLength - 1); // min length 1 frame
        newOffset = c.sourceOffset + deltaStartFrames;
        newLength = 1;
      }

      c.sourceOffset = newOffset;
      c.timelineStart += deltaStartFrames;
      c.length = newLength;
      shiftClipEnvelope(c, deltaStartFrames, sr);
      changed = true;
    }

    if (deltaEndFrames != 0) {
      qint64 newLength = c.length + deltaEndFrames;
      if (c.sourceOffset + newLength > totalFrames) {
        newLength = totalFrames - c.sourceOffset;
      }
      if (newLength < 1)
        newLength = 1;

      if (newLength != c.length) {
        c.length = newLength;
        changed = true;
      }
    }

    if (changed) {
      invalidateFlatCache(t);
      newStartSec = (double)c.timelineStart / sr;
      newLengthSec = (double)c.length / sr;
    }
  }

  if (changed) {
    if (!live) {
      emit clipsChanged(trackIndex);
    } else {
      emit clipTrimmed(trackIndex, clipIndex, newStartSec, newLengthSec);
    }
    emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
    emit trackPeaksUpdated(trackIndex);
  }
  return changed;
}

// ============================================================================
//  copyClipToTrack — copia clips entre pistas en C++ puro (sin QML bridge)
// ============================================================================
int TrackModel::copyClipToTrack(int srcTrackIndex,
                                const QVariantList &clipIndices,
                                int dstTrackIndex, double timelineStartSec,
                                bool ripple) {
  if (!isValidIndex(srcTrackIndex) || !isValidIndex(dstTrackIndex))
    return 0;
  if (clipIndices.isEmpty())
    return 0;

  int copied = 0;
  {
    QMutexLocker lock(&m_bufMutex);
    const Track &src = m_tracks[srcTrackIndex];
    Track &dst = m_tracks[dstTrackIndex];

    if (src.sources.isEmpty())
      return 0;

    const int srcSR = src.sources.first().sampleRate;
    const int dstSR =
        dst.sources.isEmpty() ? srcSR : dst.sources.first().sampleRate;

    // Encontrar el timelineStart más temprano y más tardío para calcular
    // offsets y duración.
    qint64 earliest = std::numeric_limits<qint64>::max();
    qint64 latest = 0;
    for (const QVariant &v : clipIndices) {
      const int ci = v.toInt();
      if (ci < 0 || ci >= src.clips.size())
        continue;
      if (src.clips[ci].timelineStart < earliest)
        earliest = src.clips[ci].timelineStart;
      const qint64 end = src.clips[ci].timelineStart + src.clips[ci].length;
      if (end > latest)
        latest = end;
    }
    if (earliest == std::numeric_limits<qint64>::max())
      return 0;

    const qint64 totalLen = latest - earliest;
    const qint64 pasteFrame = qint64(std::max(0.0, timelineStartSec) * dstSR);

    // Ripple: desplazar clips en destino
    if (ripple && totalLen > 0) {
      splitClipsAtLocked(dstTrackIndex, pasteFrame);
      for (auto &clip : dst.clips) {
        if (clip.timelineStart >= pasteFrame) {
          clip.timelineStart += totalLen;
        }
      }
    }

    // Mapa de deduplicación: srcSourceIdx → dstSourceIdx.
    // Evita añadir el mismo source múltiples veces cuando varios clips
    // comparten el mismo source en la pista origen.
    QHash<int, int> srcToDstSourceIdx;

    // También buscar si algún source del destino ya comparte el mismo
    // shared_ptr de samples (por una copia previa).
    auto findExistingSourceInDst = [&dst](const std::shared_ptr<QVector<float>> &samplesPtr) -> int {
      for (int i = 0; i < dst.sources.size(); ++i) {
        if (dst.sources[i].samples == samplesPtr) return i;
      }
      return -1;
    };

    for (const QVariant &v : clipIndices) {
      const int ci = v.toInt();
      if (ci < 0 || ci >= src.clips.size())
        continue;
      const Clip &srcClip = src.clips[ci];
      if (srcClip.sourceIdx < 0 || srcClip.sourceIdx >= src.sources.size())
        continue;

      int newSourceIdx;
      if (srcToDstSourceIdx.contains(srcClip.sourceIdx)) {
        // Ya copiamos este source en esta operación: reusar.
        newSourceIdx = srcToDstSourceIdx[srcClip.sourceIdx];
      } else {
        // Verificar si el destino ya tiene este source (shared_ptr identity).
        const AudioSource &srcAudio = src.sources[srcClip.sourceIdx];
        int existing = findExistingSourceInDst(srcAudio.samples);
        if (existing >= 0) {
          newSourceIdx = existing;
        } else {
          // Copiar el source a la pista destino (shared_ptr copy = O(1)).
          AudioSource dstAudio;
          dstAudio.samples = srcAudio.samples;
          dstAudio.sampleRate = srcAudio.sampleRate;
          dstAudio.channels = srcAudio.channels;
          dstAudio.peaks = srcAudio.peaks;
          dstAudio.processedSamples = srcAudio.processedSamples;
          dstAudio.mipmap = srcAudio.mipmap;
          dst.sources.append(std::move(dstAudio));
          newSourceIdx = dst.sources.size() - 1;
        }
        srcToDstSourceIdx[srcClip.sourceIdx] = newSourceIdx;
      }

      // Crear clip en la posición destino.
      const qint64 relOffset = srcClip.timelineStart - earliest;
      Clip dstClip;
      dstClip.sourceIdx = newSourceIdx;
      dstClip.timelineStart = pasteFrame + relOffset;
      dstClip.sourceOffset = srcClip.sourceOffset;
      dstClip.length = srcClip.length;
      dstClip.fadeInLen = srcClip.fadeInLen;
      dstClip.fadeOutLen = srcClip.fadeOutLen;
      dstClip.gain = srcClip.gain;
      dstClip.envelope = srcClip.envelope;
      dst.clips.append(dstClip);
      ++copied;
    }

    // Reordenar por timelineStart.
    std::sort(dst.clips.begin(), dst.clips.end(),
              [](const Clip &a, const Clip &b) {
                return a.timelineStart < b.timelineStart;
              });

    // Crossfade automático: recalcular fades basándose en solapamientos.
    for (int i = 0; i < dst.clips.size(); ++i) {
      Clip &clip = dst.clips[i];
      if (i > 0) {
        const Clip &prev = dst.clips[i - 1];
        const qint64 prevEnd = prev.timelineStart + prev.length;
        if (prevEnd > clip.timelineStart) {
          const qint64 overlap = prevEnd - clip.timelineStart;
          clip.fadeInLen = overlap;
          if (clip.fadeInLen + clip.fadeOutLen > clip.length)
            clip.fadeInLen = clip.length - clip.fadeOutLen;
        } else {
          // Si no hay solapamiento, NO reseteamos los fades si ya existían
          // (pueden ser manuales) Pero para los NUEVOS clips pegados, solemos
          // querer que el fade manual se preserve. En este caso, el sort y el
          // loop aplican a todos los clips.
        }
      }
      if (i < dst.clips.size() - 1) {
        const Clip &next = dst.clips[i + 1];
        const qint64 clipEnd = clip.timelineStart + clip.length;
        if (clipEnd > next.timelineStart) {
          const qint64 overlap = clipEnd - next.timelineStart;
          clip.fadeOutLen = overlap;
          if (clip.fadeInLen + clip.fadeOutLen > clip.length)
            clip.fadeOutLen = clip.length - clip.fadeInLen;
        }
      }
    }

    invalidateFlatCache(dst);
  }

  if (copied > 0) {
    emit clipsChanged(dstTrackIndex);
    emitRowChanged(dstTrackIndex, {DurationRole, HasAudioRole});
    emit trackPeaksUpdated(dstTrackIndex);
  }
  return copied;
}

// ============================================================================
//  Clipboard persistente (copiar / cortar / pegar entre proyectos y pistas)
// ============================================================================

bool TrackModel::copyTracks(const QVariantList &trackIndices) {
  QMutexLocker lock(&m_bufMutex);
  m_clipboardTracks.clear();
  if (trackIndices.isEmpty()) {
    lock.unlock();
    emit hasClipboardChanged();
    return false;
  }

  QList<int> sortedIndices;
  for (const QVariant &v : trackIndices) {
    int idx = v.toInt();
    if (isValidIndex(idx) && !sortedIndices.contains(idx)) {
      sortedIndices.append(idx);
    }
  }
  std::sort(sortedIndices.begin(), sortedIndices.end());

  for (int tIdx : sortedIndices) {
    const Track &t = m_tracks[tIdx];
    ClipboardTrack ct;
    ct.name = t.name;
    ct.color = t.color;
    ct.gain = t.gain;
    ct.pan = t.pan;
    ct.originalTrackIndex = tIdx;
    ct.sources = t.sources;
    ct.clips = t.clips;
    m_clipboardTracks.append(ct);
  }

  lock.unlock();
  emit hasClipboardChanged();
  return !m_clipboardTracks.isEmpty();
}

bool TrackModel::copyClips(const QVariantList &clipsList) {
  QMutexLocker lock(&m_bufMutex);
  m_clipboardTracks.clear();
  if (clipsList.isEmpty()) {
    lock.unlock();
    emit hasClipboardChanged();
    return false;
  }

  QMap<int, QList<int>> clipsByTrack;
  for (const QVariant &v : clipsList) {
    QVariantMap m = v.toMap();
    int t = m.contains("track") ? m.value("track").toInt() : m.value("sourceTrack").toInt();
    int c = m.contains("clip") ? m.value("clip").toInt() : m.value("clipIndex").toInt();
    if (isValidIndex(t)) {
      if (!clipsByTrack[t].contains(c))
        clipsByTrack[t].append(c);
    }
  }

  for (auto it = clipsByTrack.begin(); it != clipsByTrack.end(); ++it) {
    int tIdx = it.key();
    const Track &t = m_tracks[tIdx];
    const QList<int> &cIndices = it.value();

    ClipboardTrack ct;
    ct.name = t.name;
    ct.color = t.color;
    ct.gain = t.gain;
    ct.pan = t.pan;
    ct.originalTrackIndex = tIdx;

    QHash<int, int> srcMap;
    for (int ci : cIndices) {
      if (ci < 0 || ci >= t.clips.size()) continue;
      const Clip &clip = t.clips[ci];
      if (clip.sourceIdx < 0 || clip.sourceIdx >= t.sources.size()) continue;

      int newSrcIdx;
      if (srcMap.contains(clip.sourceIdx)) {
        newSrcIdx = srcMap[clip.sourceIdx];
      } else {
        ct.sources.append(t.sources[clip.sourceIdx]);
        newSrcIdx = ct.sources.size() - 1;
        srcMap[clip.sourceIdx] = newSrcIdx;
      }

      Clip copyClip = clip;
      copyClip.sourceIdx = newSrcIdx;
      ct.clips.append(copyClip);
    }

    std::sort(ct.clips.begin(), ct.clips.end(), [](const Clip &a, const Clip &b) {
      return a.timelineStart < b.timelineStart;
    });

    if (!ct.clips.isEmpty() || !cIndices.isEmpty()) {
      m_clipboardTracks.append(ct);
    }
  }

  lock.unlock();
  emit hasClipboardChanged();
  return !m_clipboardTracks.isEmpty();
}

bool TrackModel::copyRegion(double startSec, double endSec, const QVariantList &trackIndices) {
  QMutexLocker lock(&m_bufMutex);
  m_clipboardTracks.clear();
  if (endSec <= startSec) {
    lock.unlock();
    emit hasClipboardChanged();
    return false;
  }

  QList<int> tracks;
  if (trackIndices.isEmpty()) {
    for (int i = 0; i < m_tracks.size(); ++i) tracks.append(i);
  } else {
    for (const QVariant &v : trackIndices) {
      int t = v.toInt();
      if (isValidIndex(t) && !tracks.contains(t)) tracks.append(t);
    }
  }
  std::sort(tracks.begin(), tracks.end());

  for (int tIdx : tracks) {
    const Track &t = m_tracks[tIdx];
    const double sr = t.sources.isEmpty() ? 48000.0 : double(t.sources.first().sampleRate);

    ClipboardTrack ct;
    ct.name = t.name;
    ct.color = t.color;
    ct.gain = t.gain;
    ct.pan = t.pan;
    ct.originalTrackIndex = tIdx;

    QHash<int, int> srcMap;
    for (int j = 0; j < t.clips.size(); ++j) {
      const Clip &c = t.clips[j];
      double cStart = double(c.timelineStart) / sr;
      double cLen = double(c.length) / sr;
      double cEnd = cStart + cLen;

      if (cStart < endSec && cEnd > startSec) {
        if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size()) continue;

        int newSrcIdx;
        if (srcMap.contains(c.sourceIdx)) {
          newSrcIdx = srcMap[c.sourceIdx];
        } else {
          ct.sources.append(t.sources[c.sourceIdx]);
          newSrcIdx = ct.sources.size() - 1;
          srcMap[c.sourceIdx] = newSrcIdx;
        }

        double overlapStart = std::max(cStart, startSec);
        double overlapEnd = std::min(cEnd, endSec);
        double overlapLen = overlapEnd - overlapStart;
        double startOffsetSec = overlapStart - cStart;

        Clip slicedClip = c;
        slicedClip.sourceIdx = newSrcIdx;
        slicedClip.timelineStart = qint64(std::round(overlapStart * sr));
        slicedClip.sourceOffset = c.sourceOffset + qint64(std::round(startOffsetSec * sr));
        slicedClip.length = qint64(std::round(overlapLen * sr));
        if (startOffsetSec > 0.0) slicedClip.fadeInLen = 0;
        if (overlapEnd < cEnd) slicedClip.fadeOutLen = 0;

        ct.clips.append(slicedClip);
      }
    }

    if (!ct.clips.isEmpty()) {
      m_clipboardTracks.append(ct);
    }
  }

  lock.unlock();
  emit hasClipboardChanged();
  return !m_clipboardTracks.isEmpty();
}

bool TrackModel::copyTrackRegions(const QVariantMap &regions) {
  QMutexLocker lock(&m_bufMutex);
  m_clipboardTracks.clear();
  if (regions.isEmpty()) {
    lock.unlock();
    emit hasClipboardChanged();
    return false;
  }

  QList<int> sortedTracks;
  for (auto it = regions.constBegin(); it != regions.constEnd(); ++it) {
    bool ok = false;
    int t = it.key().toInt(&ok);
    if (ok && isValidIndex(t) && !sortedTracks.contains(t)) {
      sortedTracks.append(t);
    }
  }
  std::sort(sortedTracks.begin(), sortedTracks.end());

  for (int tIdx : sortedTracks) {
    const Track &t = m_tracks[tIdx];
    const double sr = t.sources.isEmpty() ? 48000.0 : double(t.sources.first().sampleRate);

    QVariantMap rMap = regions.value(QString::number(tIdx)).toMap();
    double startSec = rMap.value("start", 0.0).toDouble();
    double endSec = rMap.value("end", 0.0).toDouble();
    if (endSec <= startSec) continue;

    ClipboardTrack ct;
    ct.name = t.name;
    ct.color = t.color;
    ct.gain = t.gain;
    ct.pan = t.pan;
    ct.originalTrackIndex = tIdx;

    QHash<int, int> srcMap;
    for (int j = 0; j < t.clips.size(); ++j) {
      const Clip &c = t.clips[j];
      double cStart = double(c.timelineStart) / sr;
      double cLen = double(c.length) / sr;
      double cEnd = cStart + cLen;

      if (cStart < endSec && cEnd > startSec) {
        if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size()) continue;

        int newSrcIdx;
        if (srcMap.contains(c.sourceIdx)) {
          newSrcIdx = srcMap[c.sourceIdx];
        } else {
          ct.sources.append(t.sources[c.sourceIdx]);
          newSrcIdx = ct.sources.size() - 1;
          srcMap[c.sourceIdx] = newSrcIdx;
        }

        double overlapStart = std::max(cStart, startSec);
        double overlapEnd = std::min(cEnd, endSec);
        double overlapLen = overlapEnd - overlapStart;
        double startOffsetSec = overlapStart - cStart;

        Clip slicedClip = c;
        slicedClip.sourceIdx = newSrcIdx;
        slicedClip.timelineStart = qint64(std::round(overlapStart * sr));
        slicedClip.sourceOffset = c.sourceOffset + qint64(std::round(startOffsetSec * sr));
        slicedClip.length = qint64(std::round(overlapLen * sr));
        if (startOffsetSec > 0.0) slicedClip.fadeInLen = 0;
        if (overlapEnd < cEnd) slicedClip.fadeOutLen = 0;

        ct.clips.append(slicedClip);
      }
    }

    if (!ct.clips.isEmpty()) {
      m_clipboardTracks.append(ct);
    }
  }

  lock.unlock();
  emit hasClipboardChanged();
  return !m_clipboardTracks.isEmpty();
}

void TrackModel::clearClipboard() {
  QMutexLocker lock(&m_bufMutex);
  m_clipboardTracks.clear();
  lock.unlock();
  emit hasClipboardChanged();
}

int TrackModel::pasteClipboardInternal(int targetTrackIndex, double timelineStartSec, bool ripple) {
  QMutexLocker lock(&m_bufMutex);
  const QVector<ClipboardTrack> cb = m_clipboardTracks; // copia barata (implicit sharing)
  return pasteClipboardInternal(cb, targetTrackIndex, timelineStartSec, ripple);
}

// Variante con portapapeles explícito: el redo del undo pega el contenido
// capturado al hacer push, no lo que haya en el portapapeles en ese momento.
int TrackModel::pasteClipboardInternal(const QVector<ClipboardTrack> &cb,
                                       int targetTrackIndex, double timelineStartSec,
                                       bool ripple) {
  QMutexLocker lock(&m_bufMutex);
  if (cb.isEmpty())
    return 0;

  double earliestSec = std::numeric_limits<double>::max();
  double latestSec = 0.0;
  for (const auto &ct : cb) {
    for (const auto &c : ct.clips) {
      double sr = 48000.0;
      if (c.sourceIdx >= 0 && c.sourceIdx < ct.sources.size()) {
        sr = double(ct.sources[c.sourceIdx].sampleRate);
      }
      double cStart = double(c.timelineStart) / sr;
      double cEnd = cStart + double(c.length) / sr;
      if (cStart < earliestSec) earliestSec = cStart;
      if (cEnd > latestSec) latestSec = cEnd;
    }
  }
  if (earliestSec == std::numeric_limits<double>::max()) {
    earliestSec = 0.0;
    latestSec = 0.0;
  }

  int minOrigTrack = std::numeric_limits<int>::max();
  for (const auto &ct : cb) {
    if (ct.originalTrackIndex < minOrigTrack)
      minOrigTrack = ct.originalTrackIndex;
  }

  int totalClipsPasted = 0;
  QVector<int> modifiedTracks;

  for (const auto &ct : cb) {
    int dstTrackIndex = targetTrackIndex + (ct.originalTrackIndex - minOrigTrack);
    if (!isValidIndex(dstTrackIndex))
      continue;

    Track &dst = m_tracks[dstTrackIndex];
    const int dstSR = dst.sources.isEmpty() ? 48000 : dst.sources.first().sampleRate;
    const qint64 pasteBaseFrame = qint64(std::max(0.0, timelineStartSec) * dstSR);
    const qint64 totalLenFrames = qint64((latestSec - earliestSec) * dstSR);

    if (ripple && totalLenFrames > 0 && !dst.clips.isEmpty()) {
      splitClipsAtLocked(dstTrackIndex, pasteBaseFrame);
      for (auto &clip : dst.clips) {
        if (clip.timelineStart >= pasteBaseFrame) {
          clip.timelineStart += totalLenFrames;
        }
      }
    }

    QHash<int, int> ctToDstSourceIdx;
    auto findExistingSourceInDst = [&dst](const std::shared_ptr<QVector<float>> &samplesPtr,
                                          const std::shared_ptr<MmapAudioBuffer> &mmapPtr) -> int {
      for (int i = 0; i < dst.sources.size(); ++i) {
        if (samplesPtr && dst.sources[i].samples == samplesPtr) return i;
        if (mmapPtr && dst.sources[i].mmapBuffer == mmapPtr) return i;
      }
      return -1;
    };

    for (const Clip &srcClip : ct.clips) {
      if (srcClip.sourceIdx < 0 || srcClip.sourceIdx >= ct.sources.size())
        continue;

      int newSourceIdx;
      if (ctToDstSourceIdx.contains(srcClip.sourceIdx)) {
        newSourceIdx = ctToDstSourceIdx[srcClip.sourceIdx];
      } else {
        const AudioSource &srcAudio = ct.sources[srcClip.sourceIdx];
        int existing = findExistingSourceInDst(srcAudio.samples, srcAudio.mmapBuffer);
        if (existing >= 0) {
          newSourceIdx = existing;
        } else {
          AudioSource dstAudio;
          dstAudio.samples = srcAudio.samples;
          dstAudio.mmapBuffer = srcAudio.mmapBuffer;
          dstAudio.sampleRate = srcAudio.sampleRate;
          dstAudio.channels = srcAudio.channels;
          dstAudio.peaks = srcAudio.peaks;
          dstAudio.processedSamples = srcAudio.processedSamples;
          dstAudio.mipmap = srcAudio.mipmap;
          dstAudio.isDirty = true;
          dst.sources.append(std::move(dstAudio));
          newSourceIdx = dst.sources.size() - 1;
        }
        ctToDstSourceIdx[srcClip.sourceIdx] = newSourceIdx;
      }

      double srcSR = double(ct.sources[srcClip.sourceIdx].sampleRate);
      if (srcSR <= 0.0) srcSR = 48000.0;
      double clipStartSec = double(srcClip.timelineStart) / srcSR;
      double relOffsetSec = clipStartSec - earliestSec;
      qint64 dstTimelineStart = pasteBaseFrame + qint64(std::round(relOffsetSec * dstSR));

      Clip dstClip = srcClip;
      dstClip.sourceIdx = newSourceIdx;
      dstClip.timelineStart = std::max<qint64>(0, dstTimelineStart);
      if (int(srcSR) != dstSR) {
        dstClip.sourceOffset = qint64(std::round(double(srcClip.sourceOffset) * dstSR / srcSR));
        dstClip.length = qint64(std::round(double(srcClip.length) * dstSR / srcSR));
        dstClip.fadeInLen = qint64(std::round(double(srcClip.fadeInLen) * dstSR / srcSR));
        dstClip.fadeOutLen = qint64(std::round(double(srcClip.fadeOutLen) * dstSR / srcSR));
      }

      dst.clips.append(dstClip);
      totalClipsPasted++;
    }

    std::sort(dst.clips.begin(), dst.clips.end(), [](const Clip &a, const Clip &b) {
      return a.timelineStart < b.timelineStart;
    });

    for (int i = 0; i < dst.clips.size(); ++i) {
      Clip &clip = dst.clips[i];
      if (i > 0) {
        const Clip &prev = dst.clips[i - 1];
        const qint64 prevEnd = prev.timelineStart + prev.length;
        if (prevEnd > clip.timelineStart) {
          const qint64 overlap = prevEnd - clip.timelineStart;
          clip.fadeInLen = overlap;
          if (clip.fadeInLen + clip.fadeOutLen > clip.length)
            clip.fadeInLen = clip.length - clip.fadeOutLen;
        }
      }
      if (i < dst.clips.size() - 1) {
        const Clip &next = dst.clips[i + 1];
        const qint64 clipEnd = clip.timelineStart + clip.length;
        if (clipEnd > next.timelineStart) {
          const qint64 overlap = clipEnd - next.timelineStart;
          clip.fadeOutLen = overlap;
          if (clip.fadeInLen + clip.fadeOutLen > clip.length)
            clip.fadeOutLen = clip.length - clip.fadeInLen;
        }
      }
    }

    invalidateFlatCache(dst);
    modifiedTracks.append(dstTrackIndex);
  }

  lock.unlock();

  for (int tIdx : modifiedTracks) {
    emit clipsChanged(tIdx);
    emitRowChanged(tIdx, {DurationRole, HasAudioRole});
    emit trackPeaksUpdated(tIdx);
  }

  return totalClipsPasted;
}

// ============================================================================
//  Lectura: aplanado y acceso a peaks
// ============================================================================
QVector<float> TrackModel::trackSamples(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return {};
  const Track &t = m_tracks[index];
  if (!t.flatCacheValid)
    rebuildFlatCache(t);
  return t.flatCache;
}

const float *TrackModel::trackSamplesData(int index, int *outFrames,
                                          int *outChannels,
                                          int *outSampleRate) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index)) {
    if (outFrames)
      *outFrames = 0;
    if (outChannels)
      *outChannels = 0;
    if (outSampleRate)
      *outSampleRate = 48000;
    return nullptr;
  }
  const Track &t = m_tracks[index];
  if (!t.flatCacheValid)
    rebuildFlatCache(t);
  const int ch = t.sources.isEmpty() ? 2 : t.sources.first().channels;
  const int sr = t.sources.isEmpty() ? 48000 : t.sources.first().sampleRate;
  if (outFrames)
    *outFrames = ch > 0 ? int(t.flatCache.size() / ch) : 0;
  if (outChannels)
    *outChannels = ch;
  if (outSampleRate)
    *outSampleRate = sr;
  return t.flatCache.constData();
}

// ============================================================================
//  readMixSegment — lectura directa de clips sin flatCache
// ============================================================================
void TrackModel::readMixSegment(int index, qint64 startFrame, int nFrames,
                                float *outBuf) const {
  if (!outBuf || nFrames <= 0) return;

  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index)) {
    std::memset(outBuf, 0, sizeof(float) * nFrames * 2);
    return;
  }

  const Track &t = m_tracks[index];
  // La salida es SIEMPRE estéreo entrelazado (L,R por frame): es lo que espera AudioEngine.
  constexpr int ch = 2;

  // Inicializar a silencio
  std::memset(outBuf, 0, sizeof(float) * nFrames * ch);

  if (t.clips.isEmpty() || t.sources.isEmpty()) return;

  const qint64 endFrame = startFrame + nFrames;

  // Iterar solo los clips que se solapan con [startFrame, endFrame)
  for (const auto &c : t.clips) {
    if (c.muted) continue;
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size()) continue;

    const qint64 clipEnd = c.timelineStart + c.length;

    // Saltar clips que no se solapan con la ventana solicitada
    if (clipEnd <= startFrame) continue;
    // No usar break: si algún camino deja clips desordenados, los
    // posteriores se dejarían de oír (export usa otra ruta y sí los incluye).
    if (c.timelineStart >= endFrame) continue;

    const auto &src = t.sources[c.sourceIdx];
    const qint64 srcTotalFrames = src.channels > 0 ? (src.samplesSize() / src.channels) : 0;

    // Calcular el rango de solapamiento en coordenadas de línea temporal
    const qint64 ovStart = std::max(c.timelineStart, startFrame);
    const qint64 ovEnd = std::min(clipEnd, endFrame);
    if (ovEnd <= ovStart) continue;

    // Mapear a coordenadas del source
    const qint64 srcOffset = c.sourceOffset + (ovStart - c.timelineStart);
    const qint64 copyN = std::min<qint64>(ovEnd - ovStart,
                                           srcTotalFrames - srcOffset);
    if (copyN <= 0 || srcOffset < 0 || srcOffset >= srcTotalFrames) continue;

    // Punteros al origen y destino
    const float *srcBuf = src.samplesConstData() + srcOffset * src.channels;
    float *dst = outBuf + (ovStart - startFrame) * ch;
    const int srcCh = src.channels;
    if (srcCh < 1) continue;

    // Determinar wet/dry del denoiser si aplica
    const float *wetBuf = nullptr;
    float denoiseMix = 0.0f;
    if (t.fxChain && t.fxChain->deNoiser() &&
        t.fxChain->deNoiser()->enabled()) {
      denoiseMix = t.fxChain->deNoiser()->reduction();
      if (denoiseMix > 0.0f &&
          src.processedVec().size() == src.samplesSize()) {
        wetBuf = src.processedVec().constData() + srcOffset * src.channels;
      } else {
        denoiseMix = 0.0f;
      }
    }

    auto getSrcSample = [&](qint64 frameIdx, int channelIdx) -> float {
      float s = 0.0f;
      if (srcCh == ch) {
        s = srcBuf[frameIdx * srcCh + channelIdx];
        if (wetBuf) {
          s = s * (1.0f - denoiseMix) + wetBuf[frameIdx * srcCh + channelIdx] * denoiseMix;
        }
      } else if (srcCh == 1 && ch == 2) {
        s = srcBuf[frameIdx];
        if (wetBuf) {
          s = s * (1.0f - denoiseMix) + wetBuf[frameIdx] * denoiseMix;
        }
      } else if (srcCh == 2 && ch == 1) {
        s = 0.5f * (srcBuf[frameIdx * 2] + srcBuf[frameIdx * 2 + 1]);
        if (wetBuf) {
          float ws = 0.5f * (wetBuf[frameIdx * 2] + wetBuf[frameIdx * 2 + 1]);
          s = s * (1.0f - denoiseMix) + ws * denoiseMix;
        }
      } else {
        int cIdx = std::min(channelIdx, srcCh - 1);
        s = srcBuf[frameIdx * srcCh + cIdx];
        if (wetBuf) {
          s = s * (1.0f - denoiseMix) + wetBuf[frameIdx * srcCh + cIdx] * denoiseMix;
        }
      }
      return s;
    };

    // Offset del frame dentro del clip (para calcular fades/envelope)
    const qint64 clipLocalStart = ovStart - c.timelineStart;

    if (!c.envelope.isEmpty()) {
      // Envelope mode: mezcla con ganancia de envelope
      const double sr = src.sampleRate > 0 ? double(src.sampleRate) : 48000.0;
      int envIdx = 0;
      const int nNodes = c.envelope.size();
      for (qint64 i = 0; i < copyN; ++i) {
        const double tSec = double(clipLocalStart + i) / sr;
        float g = 1.0f;
        if (nNodes == 1) {
          g = c.envelope[0].y();
        } else {
          while (envIdx < nNodes - 1 && tSec >= c.envelope[envIdx + 1].x()) {
            envIdx++;
          }
          if (envIdx == 0 && tSec <= c.envelope[0].x()) {
            g = c.envelope[0].y();
          } else if (envIdx >= nNodes - 1) {
            g = c.envelope[nNodes - 1].y();
          } else {
            const double t0 = c.envelope[envIdx].x();
            const float v0 = c.envelope[envIdx].y();
            const double t1 = c.envelope[envIdx + 1].x();
            const float v1 = c.envelope[envIdx + 1].y();
            const double frac = (tSec - t0) / (t1 - t0);
            g = float(v0 + frac * (v1 - v0));
          }
        }
        for (int k = 0; k < ch; ++k) {
          dst[i * ch + k] += getSrcSample(i, k) * g;
        }
      }
    } else {
      // Fade in / fade out mode
      const float cg = c.gain;
      const qint64 fin = std::min<qint64>(c.fadeInLen, c.length);
      const qint64 fout = std::min<qint64>(c.fadeOutLen, c.length);

      for (qint64 i = 0; i < copyN; ++i) {
        const qint64 frameInClip = clipLocalStart + i;
        float g = cg;

        // Fade in
        if (frameInClip < fin) {
          g = float(frameInClip + 1) / float(fin) * cg;
        }
        // Fade out
        else if (frameInClip >= c.length - fout) {
          const qint64 fadeFrame = frameInClip - (c.length - fout);
          g = float(fout - fadeFrame) / float(fout) * cg;
        }

        for (int k = 0; k < ch; ++k) {
          dst[i * ch + k] += getSrcSample(i, k) * g;
        }
      }
    }
  }
}

int TrackModel::trackSampleRate(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return 48000;
  const Track &t = m_tracks[index];
  return t.sources.isEmpty() ? 48000 : t.sources.first().sampleRate;
}

int TrackModel::trackChannels(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return 2;
  const Track &t = m_tracks[index];
  return t.sources.isEmpty() ? 2 : t.sources.first().channels;
}

// ============================================================================
//  Peaks
// ============================================================================
QVariantList TrackModel::trackPeaks(int index) const {
  QMutexLocker lock(&m_bufMutex);
  QVariantList out;
  if (!isValidIndex(index))
    return out;
  const Track &t = m_tracks[index];
  if (t.clips.isEmpty())
    return out;

  // Construir una lista aplanada de peaks en coordenadas de línea temporal.
  // Tamaño = totalFrames / PEAK_WINDOW_FRAMES, ceros por defecto (brechas).
  qint64 maxFrames = 0;
  for (const auto &c : t.clips) {
    maxFrames = std::max(maxFrames, c.timelineStart + c.length);
  }
  if (maxFrames <= 0)
    return out;

  const int totalWindows =
      int((maxFrames + PEAK_WINDOW_FRAMES - 1) / PEAK_WINDOW_FRAMES);
  QVector<float> flat(totalWindows, 0.0f);

  for (const auto &c : t.clips) {
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      continue;
    const auto &src = t.sources[c.sourceIdx];
    if (c.length <= 0)
      continue;

    // Windows del source que cubre este clip (en frames).
    const qint64 srcStart = c.sourceOffset;
    const qint64 srcEnd = c.sourceOffset + c.length;
    // Recorrer ventanas en coordenadas del source y mapear a timeline.
    const qint64 firstSrcWin = srcStart / PEAK_WINDOW_FRAMES;
    const qint64 lastSrcWin = (srcEnd - 1) / PEAK_WINDOW_FRAMES;
    for (qint64 w = firstSrcWin; w <= lastSrcWin; ++w) {
      if (w < 0 || w >= src.peaks.size())
        continue;
      // Posición temporal equivalente
      const qint64 srcWinFrame = w * PEAK_WINDOW_FRAMES;
      const qint64 tlFrame = c.timelineStart + (srcWinFrame - c.sourceOffset);
      const qint64 tlWin = tlFrame / PEAK_WINDOW_FRAMES;
      if (tlWin < 0 || tlWin >= flat.size())
        continue;
      flat[tlWin] = std::max(flat[tlWin], src.peaks[w]);
    }
  }

  out.reserve(flat.size());
  for (float v : flat)
    out.append(v);
  return out;
}

std::shared_ptr<AudioMipmap> TrackModel::clipMipmap(int trackIndex,
                                                    int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return nullptr;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return nullptr;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return nullptr;
  return t.sources[c.sourceIdx].mipmap;
}

bool TrackModel::clipTiming(int trackIndex, int clipIndex, double &startSec,
                            double &sourceOffsetSec, double &lengthSec) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return false;
  const Clip &c = t.clips[clipIndex];
  const double sr =
      t.sources.isEmpty() ? 48000.0 : double(t.sources.first().sampleRate);
  startSec = double(c.timelineStart) / sr;
  sourceOffsetSec = double(c.sourceOffset) / sr;
  lengthSec = double(c.length) / sr;
  return true;
}

void TrackModel::appendPeak(int index, float /*peak*/) {
  // Legacy: los peaks ahora los gestiona writeSamplesAt incrementalmente.
  // Mantenido para no romper llamadas existentes en el engine.
  Q_UNUSED(index);
}

qint64 TrackModel::clipCurrentLength(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return 0;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return 0;
  return t.clips[clipIndex].length;
}

QVector<float> TrackModel::clipRawPeaks(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return {};
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return {};
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return {};
  return t.sources[c.sourceIdx].peaks;
}

void TrackModel::rebuildPeaks(int index) {
  if (!isValidIndex(index))
    return;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];
    for (auto &src : t.sources) {
      const qint64 frames =
          src.channels > 0 ? src.samplesSize() / src.channels : 0;
      src.peaks.clear();
      updateSourcePeaksInRange(src, 0, frames);
      // Also rebuild mipmap when peaks are rebuilt
      if (src.mipmap) {
        loadSourceMipmap(src);
      }
    }
  }
  emit trackPeaksUpdated(index);
}

void TrackModel::clearPeaks(int index) {
  if (!isValidIndex(index))
    return;
  {
    QMutexLocker lock(&m_bufMutex);
    for (auto &src : m_tracks[index].sources)
      src.peaks.clear();
  }
  emit trackPeaksUpdated(index);
}

// ============================================================================
//  Niveles VU
// ============================================================================
void TrackModel::updateTrackLevel(int index, float leftLevel,
                                  float rightLevel) {
  {
    QMutexLocker lock(&m_bufMutex);
    if (!isValidIndex(index))
      return;
    m_tracks[index].levelLeft = leftLevel;
    m_tracks[index].levelRight = rightLevel;
  }
  // NO emitir trackLevelsChanged() aquí: esta función se llama desde el
  // hilo de audio (JACK callback) y las señales de Qt hacia QML deben
  // emitirse desde el hilo principal. El AudioEngine::onUpdateTimer()
  // se encarga de emitir la señal periódicamente (~30fps).
}

float TrackModel::getTrackLevelLeft(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return 0.0f;
  return m_tracks[index].levelLeft;
}

float TrackModel::getTrackLevelRight(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return 0.0f;
  return m_tracks[index].levelRight;
}

float TrackModel::getTrackPan(int index) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(index))
    return 0.0f;
  return m_tracks[index].pan;
}

void TrackModel::prepareForPlayback() {
  QMutexLocker lock(&m_bufMutex);
  for (const auto &t : m_tracks) {
    if (!t.flatCacheValid)
      rebuildFlatCache(t);
  }
}

void TrackModel::freeFlatCaches() {
  QMutexLocker lock(&m_bufMutex);
  for (auto &t : m_tracks) {
    invalidateFlatCache(t);
  }
  qDebug() << "[TrackModel] Flat caches freed to reclaim RAM";
}

// ============================================================================
//  Serialización (ProjectIO)
// ============================================================================
int TrackModel::trackSourceCount(int trackIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return 0;
  return m_tracks[trackIndex].sources.size();
}

QString TrackModel::trackSourceName(int trackIndex, int sourceIdx) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return QString();
  const auto &srcs = m_tracks[trackIndex].sources;
  if (sourceIdx < 0 || sourceIdx >= srcs.size())
    return QString();
  return srcs[sourceIdx].name;
}

void TrackModel::setTrackSourceName(int trackIndex, int sourceIdx,
                                    const QString &name) {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return;
  auto &srcs = m_tracks[trackIndex].sources;
  if (sourceIdx < 0 || sourceIdx >= srcs.size())
    return;
  srcs[sourceIdx].name = name;
}

QVector<float> TrackModel::trackSourceSamples(int trackIndex, int sourceIdx,
                                              int *outSampleRate,
                                              int *outChannels) const {
  QMutexLocker lock(&m_bufMutex);
  if (outSampleRate)
    *outSampleRate = 48000;
  if (outChannels)
    *outChannels = 2;
  if (!isValidIndex(trackIndex))
    return {};
  const Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size())
    return {};
  const AudioSource &src = t.sources[sourceIdx];
  if (outSampleRate)
    *outSampleRate = src.sampleRate;
  if (outChannels)
    *outChannels = src.channels;
  if (src.isMmapped()) {
    QVector<float> vec(src.samplesSize());
    std::memcpy(vec.data(), src.samplesConstData(), src.samplesSize() * sizeof(float));
    return vec;
  }
  return src.samplesVec();
}

const float *TrackModel::trackSourceData(int trackIndex, int sourceIdx,
                                         qint64 *outSizeFloats,
                                         int *outSampleRate,
                                         int *outChannels) const {
  QMutexLocker lock(&m_bufMutex);
  if (outSampleRate)
    *outSampleRate = 48000;
  if (outChannels)
    *outChannels = 2;
  if (outSizeFloats)
    *outSizeFloats = 0;
  if (!isValidIndex(trackIndex))
    return nullptr;
  const Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size())
    return nullptr;
  const AudioSource &src = t.sources[sourceIdx];
  if (outSampleRate)
    *outSampleRate = src.sampleRate;
  if (outChannels)
    *outChannels = src.channels;
  if (outSizeFloats)
    *outSizeFloats = src.samplesSize();
  return src.samplesConstData();
}

bool TrackModel::trackSourceSnapshot(int trackIndex, int sourceIdx, SourceSnapshot &out) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  const Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size())
    return false;
  const AudioSource &src = t.sources[sourceIdx];
  if (src.channels <= 0)
    return false;
  const qint64 totalFloats = src.samplesSize();
  if (totalFloats <= 0)
    return false;
  out.sampleRate = src.sampleRate;
  out.channels = src.channels;
  out.frames = totalFloats / src.channels;
  out.mmapBuffer = src.mmapBuffer;
  out.samples = src.samples;
  return out.data() != nullptr && out.frames > 0;
}

bool TrackModel::isSourceDirty(int trackIndex, int sourceIdx) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  const Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size())
    return false;
  return t.sources[sourceIdx].isDirty;
}

void TrackModel::setSourceDirty(int trackIndex, int sourceIdx, bool dirty) {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return;
  Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size())
    return;
  t.sources[sourceIdx].isDirty = dirty;
}

bool TrackModel::isSourceRecording(int trackIndex, int sourceIdx) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  const Track &t = m_tracks[trackIndex];
  if (t.recordingClipIdx < 0 || t.recordingClipIdx >= t.clips.size())
    return false;
  return t.clips[t.recordingClipIdx].sourceIdx == sourceIdx;
}

void TrackModel::stopRecoveryWorker() {
  // El hilo de volcado de la grabación usa m_recoveryWorker bajo m_bufMutex.
  RecoveryWorker *w = nullptr;
  {
    QMutexLocker lock(&m_bufMutex);
    w = m_recoveryWorker;
    m_recoveryWorker = nullptr;
  }
  delete w;
}

QVariantMap TrackModel::getSourceSamples(int trackIndex, int sourceIdx) const {
  QMutexLocker lock(&m_bufMutex);
  QVariantMap result;

  if (!isValidIndex(trackIndex)) {
    result["error"] = "Invalid track index";
    return result;
  }

  const Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size()) {
    result["error"] = "Invalid source index";
    return result;
  }

  const AudioSource &src = t.sources[sourceIdx];

  // Convert samples to QVariantList for QML
  const qint64 nSamples = src.samplesSize();
  const float *sData = src.samplesConstData();
  QVariantList samplesList;
  samplesList.reserve(std::min<qint64>(nSamples, 1000000));
  for (qint64 i = 0; i < nSamples; ++i) {
    samplesList.append(sData[i]);
  }

  result["samples"] = samplesList;
  result["sampleRate"] = src.sampleRate;
  result["channels"] = src.channels;
  result["success"] = true;

  return result;
}

void TrackModel::reset() {
  beginResetModel();
  QVector<TrackFxChain *> oldChains;
  {
    QMutexLocker lock(&m_bufMutex);
    for (const auto &t : m_tracks)
      if (t.fxChain)
        oldChains.append(t.fxChain);
    m_tracks.clear();
  }
  endResetModel();
  for (TrackFxChain *fc : oldChains)
    fc->deleteLater();
  emit countChanged();
  emit armedChanged();
}

int TrackModel::addTrackFromSnapshot(const QVariantMap &meta) {
  beginInsertRows(QModelIndex(), m_tracks.size(), m_tracks.size());
  Track t;
  t.name = meta.value("name", "Pista").toString();
  t.color = QColor(meta.value("color", "#3498db").toString());
  t.inputDeviceId = meta.value("inputDeviceId").toString();
  t.inputDeviceName = meta.value("inputDeviceName").toString();
  t.inputMode = meta.value("inputMode", 0).toInt();
  t.inputChannelIndex = meta.value("inputChannelIndex", -1).toInt();
  t.gain = meta.value("gain", 1.0f).toFloat();
  t.pan = std::max(-1.0f, std::min(1.0f, meta.value("pan", 0.0f).toFloat()));
  t.muted = meta.value("muted", false).toBool();
  t.solo = meta.value("solo", false).toBool();
  t.armed = false; // no conservamos armed entre sesiones
  t.fxChain = new TrackFxChain(this);
  // Sin esta conexión el DeNoiser nunca arrancaba en proyectos cargados.
  connectFxChain(t.fxChain);
  int newIndex;
  {
    QMutexLocker lock(&m_bufMutex);
    m_tracks.append(t);
    newIndex = m_tracks.size() - 1;
  }
  endInsertRows();
  emit countChanged();
  return newIndex;
}

int TrackModel::addSourceToTrack(int trackIndex, const QVector<float> &samples,
                                 int sampleRate, int channels) {
  if (!isValidIndex(trackIndex))
    return -1;
  int idx;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    AudioSource s;
    s.samples = std::make_shared<QVector<float>>(samples);
    s.sampleRate = sampleRate;
    s.channels = channels;
    s.mipmap = std::make_shared<AudioMipmap>();
    s.mipmap->loadFromVector(s.samplesVec(), channels, sampleRate);
    t.sources.append(std::move(s));
    idx = t.sources.size() - 1;
    // Peaks del nuevo source
    const qint64 frames =
        channels > 0 ? t.sources[idx].samplesSize() / channels : 0;
    updateSourcePeaksInRange(t.sources[idx], 0, frames);
    invalidateFlatCache(t);
  }
  emit trackPeaksUpdated(trackIndex);
  return idx;
}

int TrackModel::addSourceToTrack(int trackIndex, QVector<float> &&samples,
                                 int sampleRate, int channels) {
  if (!isValidIndex(trackIndex))
    return -1;
  int idx;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    AudioSource s;
    s.sampleRate = sampleRate;
    s.channels = channels;

    const qint64 totalFloats = samples.size();
    if (totalFloats >= MmapAudioBuffer::MMAP_THRESHOLD_FLOATS) {
      // Source grande: mover datos a mmap y liberar el heap.
      auto mmBuf = std::make_shared<MmapAudioBuffer>();
      if (mmBuf->fromVector(samples.constData(), totalFloats)) {
        s.mmapBuffer = std::move(mmBuf);
        s.samples = std::make_shared<QVector<float>>(); // heap vacío
        qDebug() << "[MmapAudioBuffer] Source mapeado en disco:"
                 << totalFloats << "floats (" << (totalFloats * 4 / 1048576) << "MB)";
      } else {
        // Fallback a heap si mmap falla.
        qWarning() << "[MmapAudioBuffer] mmap falló, usando heap como fallback";
        s.samples = std::make_shared<QVector<float>>(std::move(samples));
      }
    } else {
      // Source pequeño: heap normal (move, sin copia).
      s.samples = std::make_shared<QVector<float>>(std::move(samples));
    }

    s.mipmap = std::make_shared<AudioMipmap>();
    // Cargar mipmap desde datos (mmap o heap). Con mmap NO se copia a RAM: el mipmap lee del buffer
    // mapeado y lo mantiene vivo (antes cada pista larga duplicaba su tamaño entero en memoria).
    if (s.isMmapped()) {
      s.mipmap->loadExternal(s.mmapBuffer->constData(), qint64(s.mmapBuffer->size()),
                             channels, sampleRate, s.mmapBuffer);
    } else {
      s.mipmap->loadFromVector(s.samplesVec(), channels, sampleRate);
    }

    t.sources.append(std::move(s));
    idx = t.sources.size() - 1;
    const qint64 frames =
        channels > 0 ? t.sources[idx].samplesSize() / channels : 0;
    updateSourcePeaksInRange(t.sources[idx], 0, frames);
    invalidateFlatCache(t);
  }
  emit trackPeaksUpdated(trackIndex);
  return idx;
}

int TrackModel::addClipRaw(int trackIndex, int sourceIdx, qint64 timelineStart,
                            qint64 sourceOffset, qint64 length,
                            qint64 fadeInLen, qint64 fadeOutLen, float gain,
                            const QVariantList &envelope) {
  if (length <= 0)
    return -1;
  int insertedAt = -1;
  {
    QMutexLocker lock(&m_bufMutex);
    if (!isValidIndex(trackIndex))
      return -1;
    Track &t = m_tracks[trackIndex];
    if (sourceIdx < 0 || sourceIdx >= t.sources.size())
      return -1;
    Clip c;
    c.sourceIdx = sourceIdx;
    c.timelineStart = timelineStart;
    c.sourceOffset = sourceOffset;
    c.length = length;
    c.fadeInLen = std::max<qint64>(0, std::min(fadeInLen, length));
    c.fadeOutLen =
        std::max<qint64>(0, std::min(fadeOutLen, length - c.fadeInLen));
    c.gain = gain;
    for (const QVariant &v : envelope) {
      const QVariantMap node = v.toMap();
      c.envelope.append(QPointF(node["x"].toDouble(), node["y"].toDouble()));
    }
    // Insertar en orden (tras los clips con el mismo inicio).
    auto pos = std::upper_bound(t.clips.begin(), t.clips.end(), c.timelineStart,
                                [](qint64 v, const Clip &o) { return v < o.timelineStart; });
    insertedAt = int(pos - t.clips.begin());
    t.clips.insert(insertedAt, c);
    if (t.recordingClipIdx >= insertedAt)
      ++t.recordingClipIdx;
    invalidateFlatCache(t);
  }
  emit clipsChanged(trackIndex);
  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
  return insertedAt;
}

double TrackModel::findNearestClipEdge(double timeSec,
                                       double thresholdSec) const {
  QMutexLocker lock(&m_bufMutex);
  double nearestTime = timeSec;
  double minDistance = thresholdSec;

  for (const Track &t : m_tracks) {
    const double sr = t.sources.isEmpty()
                          ? 48000.0
                          : static_cast<double>(t.sources.first().sampleRate);
    if (sr <= 0)
      continue;

    for (const Clip &c : t.clips) {
      double startSec = static_cast<double>(c.timelineStart) / sr;
      double endSec = static_cast<double>(c.timelineStart + c.length) / sr;

      if (std::abs(startSec - timeSec) < minDistance) {
        minDistance = std::abs(startSec - timeSec);
        nearestTime = startSec;
      }
      if (std::abs(endSec - timeSec) < minDistance) {
        minDistance = std::abs(endSec - timeSec);
        nearestTime = endSec;
      }
    }
  }

  return nearestTime;
}

void TrackModel::sortClips(int trackIndex) {
  if (!isValidIndex(trackIndex))
    return;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    std::sort(t.clips.begin(), t.clips.end(), [](const Clip &a, const Clip &b) {
      return a.timelineStart < b.timelineStart;
    });
    invalidateFlatCache(t);
  }
  emit clipsChanged(trackIndex);
  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
}

// ============================================================================
//  Merge clips
// ============================================================================
int TrackModel::mergeClips(int trackIndex, const QVariantList &clipIndices) {
  if (!isValidIndex(trackIndex) || clipIndices.size() < 2)
    return 0;

  // Recoger y ordenar los índices
  QVector<int> indices;
  indices.reserve(clipIndices.size());
  for (const QVariant &v : clipIndices) {
    const int ci = v.toInt();
    indices.append(ci);
  }
  std::sort(indices.begin(), indices.end());
  // Eliminar duplicados
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  if (indices.size() < 2)
    return 0;

  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (t.clips.isEmpty() || t.sources.isEmpty())
      return 0;

    // Validar índices
    for (int ci : indices) {
      if (ci < 0 || ci >= t.clips.size())
        return 0;
    }

    const int sr = t.sources.first().sampleRate;
    const int ch = t.sources.first().channels;

    // Determinar el rango total: desde el inicio del primer clip hasta
    // el fin del último clip (incluyendo huecos intermedios)
    qint64 mergeStart = std::numeric_limits<qint64>::max();
    qint64 mergeEnd = 0;
    for (int ci : indices) {
      const Clip &c = t.clips[ci];
      mergeStart = std::min(mergeStart, c.timelineStart);
      mergeEnd = std::max(mergeEnd, c.timelineStart + c.length);
    }
    if (mergeEnd <= mergeStart)
      return 0;

    const qint64 totalFrames = mergeEnd - mergeStart;

    // Crear buffer nuevo con el audio renderizado (fades + gain aplicados)
    QVector<float> merged(totalFrames * ch, 0.0f);

    // Renderizar cada clip (gain/fades o envolvente, igual que
    // rebuildFlatCache) y SUMARLO en el destino: así los solapes con
    // crossfade se conservan (antes memcpy sobrescribía la cola del clip
    // anterior). Los clips muteados no se oyen, así que no se renderizan.
    for (int ci : indices) {
      const Clip &c = t.clips[ci];
      if (c.muted)
        continue;
      if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
        continue;
      const auto &src = t.sources[c.sourceIdx];
      const int srcCh = src.channels;
      if (srcCh <= 0)
        continue;
      const float *srcBuf = src.samplesConstData();
      if (!srcBuf)
        continue;

      const qint64 copyN = std::min<qint64>(
          c.length, (src.samplesSize() / srcCh) - c.sourceOffset);
      if (copyN <= 0)
        continue;

      // Posición relativa al inicio del merge
      const qint64 dstOffset = c.timelineStart - mergeStart;
      float *dst = merged.data() + dstOffset * ch;
      const float *s0 = srcBuf + c.sourceOffset * srcCh;

      auto srcSample = [&](qint64 i, int k) -> float {
        if (srcCh == ch)
          return s0[i * srcCh + k];
        if (srcCh == 1)
          return s0[i];
        if (ch == 1 && srcCh == 2)
          return 0.5f * (s0[i * 2] + s0[i * 2 + 1]);
        return s0[i * srcCh + std::min(k, srcCh - 1)];
      };

      // Ganancia por frame (envolvente si existe; si no, gain + fades),
      // calculada al vuelo para no reservar un buffer del tamaño del clip.
      if (!c.envelope.isEmpty()) {
        const double esr = src.sampleRate > 0 ? double(src.sampleRate) : 48000.0;
        const int nNodes = c.envelope.size();
        int envIdx = 0;
        for (qint64 i = 0; i < copyN; ++i) {
          const double tSec = double(i) / esr;
          float g = 1.0f;
          if (nNodes == 1) {
            g = c.envelope[0].y();
          } else {
            while (envIdx < nNodes - 1 && tSec >= c.envelope[envIdx + 1].x())
              envIdx++;
            if (envIdx == 0 && tSec <= c.envelope[0].x()) {
              g = c.envelope[0].y();
            } else if (envIdx >= nNodes - 1) {
              g = c.envelope[nNodes - 1].y();
            } else {
              const double t0 = c.envelope[envIdx].x();
              const float v0 = c.envelope[envIdx].y();
              const double t1 = c.envelope[envIdx + 1].x();
              const float v1 = c.envelope[envIdx + 1].y();
              const double frac = (t1 > t0) ? (tSec - t0) / (t1 - t0) : 1.0;
              g = float(v0 + frac * (v1 - v0));
            }
          }
          for (int k = 0; k < ch; ++k)
            dst[i * ch + k] += srcSample(i, k) * g;
        }
      } else {
        const float cg = c.gain;
        const qint64 fin = std::min<qint64>(c.fadeInLen, copyN);
        // fin + fout <= copyN (ver rebuildFlatCache).
        const qint64 fout = std::min<qint64>(c.fadeOutLen, copyN - fin);
        const qint64 foutRamp = std::max<qint64>(1, std::min<qint64>(c.fadeOutLen, copyN));
        const qint64 foutStart = copyN - fout;
        for (qint64 i = 0; i < copyN; ++i) {
          float g = cg;
          if (i < fin)
            g = float(i + 1) / float(fin) * cg;
          else if (i >= foutStart)
            g = float(fout - (i - foutStart)) / float(foutRamp) * cg;
          for (int k = 0; k < ch; ++k)
            dst[i * ch + k] += srcSample(i, k) * g;
        }
      }
    }

    // Crear nuevo source con el buffer fusionado
    AudioSource newSrc;
    newSrc.sampleRate = sr;
    newSrc.channels = ch;
    newSrc.samples = std::make_shared<QVector<float>>(std::move(merged));
    updateSourcePeaksInRange(newSrc, 0, totalFrames);
    // Crear mipmap para que WaveformItem pueda renderizar la onda
    newSrc.mipmap = std::make_shared<AudioMipmap>();
    newSrc.mipmap->loadFromVector(newSrc.samplesVec(), ch, sr);
    t.sources.append(std::move(newSrc));
    const int newSrcIdx = t.sources.size() - 1;

    // Eliminar los clips originales y crear uno nuevo
    // Eliminar en orden inverso para no invalidar índices
    for (int i = indices.size() - 1; i >= 0; --i) {
      t.clips.remove(indices[i]);
    }

    Clip newClip;
    newClip.sourceIdx = newSrcIdx;
    newClip.timelineStart = mergeStart;
    newClip.sourceOffset = 0;
    newClip.length = totalFrames;
    newClip.gain = 1.0f; // ya aplicamos gain en el render
    newClip.fadeInLen = 0;
    newClip.fadeOutLen = 0;
    t.clips.append(newClip);

    // Reordenar clips por timelineStart
    std::sort(t.clips.begin(), t.clips.end(), [](const Clip &a, const Clip &b) {
      return a.timelineStart < b.timelineStart;
    });

    invalidateFlatCache(t);
  }

  emit clipsChanged(trackIndex);
  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(trackIndex);
  return 1;
}

int TrackModel::mergeAllClips(int trackIndex) {
  if (!isValidIndex(trackIndex))
    return 0;
  const Track &t = m_tracks[trackIndex];
  if (t.clips.size() < 2)
    return t.clips.size();

  QVariantList allIndices;
  for (int i = 0; i < t.clips.size(); ++i)
    allIndices.append(i);
  return mergeClips(trackIndex, allIndices);
}

qint64 TrackModel::removeGaps(int trackIndex) {
  // Si trackIndex < 0, aplicar a todas las pistas.
  if (trackIndex < 0) {
    qint64 total = 0;
    for (int i = 0; i < m_tracks.size(); ++i)
      total += removeGaps(i);
    return total;
  }

  if (!isValidIndex(trackIndex))
    return 0;

  qint64 removed = 0;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (t.clips.size() < 1)
      return 0;

    // Asegurar orden.
    std::sort(t.clips.begin(), t.clips.end(), [](const Clip &a, const Clip &b) {
      return a.timelineStart < b.timelineStart;
    });

    // El primer clip se mueve al frame 0.
    qint64 nextStart = 0;
    for (int i = 0; i < t.clips.size(); ++i) {
      const qint64 gap = t.clips[i].timelineStart - nextStart;
      if (gap > 0) {
        t.clips[i].timelineStart = nextStart;
        removed += gap;
      }
      nextStart = t.clips[i].timelineStart + t.clips[i].length;
    }

    if (removed > 0)
      invalidateFlatCache(t);
  }

  if (removed > 0) {
    emit clipsChanged(trackIndex);
    emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
    emit trackPeaksUpdated(trackIndex);
  }
  return removed;
}

// Longitud actual del clip activo de grabación (segundos), o -1.
double TrackModel::recordingClipLengthSec(int trackIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return -1.0;
  const Track &t = m_tracks[trackIndex];
  if (t.recordingClipIdx < 0 || t.recordingClipIdx >= t.clips.size())
    return -1.0;
  const Clip &c = t.clips[t.recordingClipIdx];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return -1.0;
  const int sr = t.sources[c.sourceIdx].sampleRate;
  return sr > 0 ? double(c.length) / sr : -1.0;
}

int TrackModel::recordingClipIndex(int trackIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return -1;
  return m_tracks[trackIndex].recordingClipIdx;
}

// ============================================================================
//  Loudness / auto-level
// ============================================================================
double TrackModel::computeTrackLoudnessDb(int trackIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return -120.0;
  const Track &t = m_tracks[trackIndex];
  if (t.clips.isEmpty() || t.sources.isEmpty())
    return -120.0;

  // Acumular energía solo sobre los samples efectivamente cubiertos por
  // algún clip (evita diluir el RMS con silencios del timeline).
  double sumSq = 0.0;
  qint64 sampleCount = 0; // en samples (no frames), suma L+R contados aparte

  for (const auto &c : t.clips) {
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      continue;
    const AudioSource &src = t.sources[c.sourceIdx];
    if (src.channels <= 0)
      continue;
    const qint64 srcFrames = src.samplesSize() / src.channels;
    const qint64 from = c.sourceOffset;
    const qint64 to = std::min<qint64>(srcFrames, c.sourceOffset + c.length);
    if (to <= from)
      continue;

    const float *sData = src.samplesConstData();
    for (qint64 f = from; f < to; ++f) {
      for (int ch = 0; ch < src.channels; ++ch) {
        const float s = sData[f * src.channels + ch];
        sumSq += double(s) * double(s);
        ++sampleCount;
      }
    }
  }

  if (sampleCount <= 0)
    return -120.0;
  const double rms = std::sqrt(sumSq / double(sampleCount));
  if (rms < 1e-7)
    return -120.0;
  return 20.0 * std::log10(rms);
}

// ============================================================================
//  LUFS por clip (BS.1770-4 simplificado: K-weighting + gated mean-square)
// ============================================================================
double TrackModel::computeClipLoudnessLufs(int trackIndex,
                                           int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return -100.0;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return -100.0;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return -100.0;
  const AudioSource &src = t.sources[c.sourceIdx];
  if (src.channels <= 0)
    return -100.0;

  const int ch = src.channels;
  const int sr = src.sampleRate;
  const qint64 srcFrames = src.samplesSize() / ch;
  const qint64 from = c.sourceOffset;
  const qint64 to = std::min<qint64>(srcFrames, c.sourceOffset + c.length);
  const qint64 clipFrames = to - from;
  if (clipFrames < sr / 2)
    return -100.0; // mínimo 0.5s

  // K-weighting biquad filters (BS.1770-4, coeficientes para sampleRate)
  // Pre-filter shelving
  const double f0k = 1681.974450955533;
  const double Gk = 3.999843853973347;
  const double Qk = 0.7071752369554196;
  const double Kk = std::tan(M_PI * f0k / sr);
  const double Vhk = std::pow(10.0, Gk / 20.0);
  const double Vbk = std::pow(Vhk, 0.4996667741545416);
  const double a0k = 1.0 + Kk / Qk + Kk * Kk;
  double kb0 = (Vhk + Vbk * Kk / Qk + Kk * Kk) / a0k;
  double kb1 = 2.0 * (Kk * Kk - Vhk) / a0k;
  double kb2 = (Vhk - Vbk * Kk / Qk + Kk * Kk) / a0k;
  double ka1 = 2.0 * (Kk * Kk - 1.0) / a0k;
  double ka2 = (1.0 - Kk / Qk + Kk * Kk) / a0k;
  // RLB high-pass
  const double f0r = 38.13547087602444;
  const double Qr = 0.5003270373238773;
  const double Kr = std::tan(M_PI * f0r / sr);
  const double a0r = 1.0 + Kr / Qr + Kr * Kr;
  double rb0 = 1.0 / a0r;
  double rb1 = -2.0 / a0r;
  double rb2 = 1.0 / a0r;
  double ra1 = 2.0 * (Kr * Kr - 1.0) / a0r;
  double ra2 = (1.0 - Kr / Qr + Kr * Kr) / a0r;

  // State per channel (max 2)
  double kz1[2] = {}, kz2[2] = {}, rz1[2] = {}, rz2[2] = {};

  // Block-based mean-square (400ms blocks, 100ms hop)
  const qint64 blockFrames = qint64(0.4 * sr);
  const qint64 hopFrames = qint64(0.1 * sr);
  if (clipFrames < blockFrames)
    return -100.0;

  QVector<double> blockMS;
  blockMS.reserve((clipFrames - blockFrames) / hopFrames + 1);

  // Pre-compute K-weighted squared samples
  QVector<double> kSq(clipFrames * ch, 0.0);
  const int useCh = std::min(ch, 2);
  const float *sData = src.samplesConstData();
  for (qint64 i = 0; i < clipFrames; ++i) {
    for (int c2 = 0; c2 < useCh; ++c2) {
      double x = sData[(from + i) * ch + c2];
      // Pre-filter
      double yk = kb0 * x + kz1[c2];
      kz1[c2] = kb1 * x - ka1 * yk + kz2[c2];
      kz2[c2] = kb2 * x - ka2 * yk;
      // RLB
      double yr = rb0 * yk + rz1[c2];
      rz1[c2] = rb1 * yk - ra1 * yr + rz2[c2];
      rz2[c2] = rb2 * yk - ra2 * yr;
      kSq[i * useCh + c2] = yr * yr;
    }
  }

  for (qint64 start = 0; start + blockFrames <= clipFrames;
       start += hopFrames) {
    double sum = 0.0;
    for (qint64 i = 0; i < blockFrames; ++i) {
      for (int c2 = 0; c2 < useCh; ++c2) {
        sum += kSq[(start + i) * useCh + c2];
      }
    }
    blockMS.append(sum / double(blockFrames));
  }
  if (blockMS.isEmpty())
    return -100.0;

  auto msToLufs = [](double ms) {
    return ms > 0.0 ? (-0.691 + 10.0 * std::log10(ms)) : -100.0;
  };

  // Absolute gating (-70 LUFS)
  QVector<double> absGated;
  for (double ms : blockMS)
    if (msToLufs(ms) >= -70.0)
      absGated.append(ms);
  if (absGated.isEmpty())
    return -100.0;

  // Relative gating (-10 LU)
  double meanMS = 0.0;
  for (double v : absGated)
    meanMS += v;
  meanMS /= double(absGated.size());
  const double relThresh = msToLufs(meanMS) - 10.0;

  double sumFinal = 0.0;
  int countFinal = 0;
  for (double ms : absGated) {
    if (msToLufs(ms) >= relThresh) {
      sumFinal += ms;
      countFinal++;
    }
  }
  if (countFinal == 0)
    return -100.0;
  return msToLufs(sumFinal / countFinal);
}

double TrackModel::computeClipPeakDb(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return -120.0;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return -120.0;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return -120.0;
  const AudioSource &src = t.sources[c.sourceIdx];
  if (src.channels <= 0)
    return -120.0;
  const int ch = src.channels;
  const qint64 srcFrames = src.samplesSize() / ch;
  const qint64 from = c.sourceOffset;
  const qint64 to = std::min<qint64>(srcFrames, c.sourceOffset + c.length);
  if (to <= from)
    return -120.0;

  float maxAbs = 0.0f;
  const float *sData = src.samplesConstData();
  for (qint64 f = from; f < to; ++f) {
    for (int c2 = 0; c2 < ch; ++c2) {
      const float a = std::abs(sData[f * ch + c2]);
      if (a > maxAbs)
        maxAbs = a;
    }
  }
  if (maxAbs < 1e-8f)
    return -120.0;
  return 20.0 * std::log10(maxAbs);
}

float TrackModel::bakeClipGain(int trackIndex, int clipIndex,
                               float gainFactor) {
  if (!isValidIndex(trackIndex))
    return 1.0f;
  if (std::abs(gainFactor - 1.0f) < 1e-6f)
    return 1.0f;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex < 0 || clipIndex >= t.clips.size())
      return 1.0f;
    Clip &c = t.clips[clipIndex];
    if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
      return 1.0f;
    AudioSource &src = t.sources[c.sourceIdx];
    const int ch = src.channels;
    const qint64 srcFrames = src.samplesSize() / ch;
    const qint64 from = c.sourceOffset;
    const qint64 to = std::min<qint64>(srcFrames, c.sourceOffset + c.length);

    detachSamples(src, trackIndex);
    float *sData = src.samplesData();
    if (!sData)
      return 1.0f;

    // Multiplicar samples del rango del clip
    for (qint64 f = from; f < to; ++f) {
      for (int c2 = 0; c2 < ch; ++c2) {
        sData[f * ch + c2] *= gainFactor;
      }
    }

    // ── True Peak Limiting (-1 dBTP) ──────────────────────────────────
    // Si la ganancia sube el nivel, hay que asegurar que ningún sample
    // supere -1 dBTP (≈0.891). Se usa soft-clip con tanh para redondear
    // supere -1 dBTP (≈0.891). Se usa hard-clip para evitar distorsión.
    if (gainFactor > 1.0f) {
      const float ceiling = 0.891250938f; // -1 dBTP = 10^(-1/20)

      // Primer paso: detectar si hay picos sobre el ceiling
      float maxPeak = 0.0f;
      for (qint64 f = from; f < to; ++f) {
        for (int c2 = 0; c2 < ch; ++c2) {
          const float a = std::abs(sData[f * ch + c2]);
          if (a > maxPeak)
            maxPeak = a;
        }
      }

      if (maxPeak > ceiling) {
        // Aplicar recorte estricto (hard-clipping) monotónico
        for (qint64 f = from; f < to; ++f) {
          for (int c2 = 0; c2 < ch; ++c2) {
            float &s = sData[f * ch + c2];
            if (s > ceiling) {
              s = ceiling;
            } else if (s < -ceiling) {
              s = -ceiling;
            }
          }
        }
        qDebug() << "[DynNorm] True peak limiting (hard clip) aplicado al clip" << clipIndex
                 << "de pista" << trackIndex << "peak=" << maxPeak << "-> ceiling=" << ceiling;
      }
    }

    // Recalcular peaks del rango afectado
    updateSourcePeaksInRange(src, from, to);

    // Rebuild mipmap
    if (src.mipmap) {
      loadSourceMipmap(src);
    } else {
      src.mipmap = std::make_shared<AudioMipmap>();
      loadSourceMipmap(src);
    }

    invalidateFlatCache(t);
    src.isDirty = true;
  }
  emit trackPeaksUpdated(trackIndex);
  emit clipsChanged(trackIndex);
  return gainFactor;
}

int TrackModel::autoLevelTracks(double targetDb) {
  int affected = 0;
  const int n = m_tracks.size();
  for (int i = 0; i < n; ++i) {
    const double db = computeTrackLoudnessDb(i);
    if (db <= -119.0)
      continue; // pista vacía
    const double deltaDb = targetDb - db;
    double gain = std::pow(10.0, deltaDb / 20.0);
    // Clamp razonable para evitar amplificar ruido o silenciar
    if (gain < 0.05)
      gain = 0.05;
    if (gain > 8.0)
      gain = 8.0;
    // Multiplica el gain existente (no sobrescribe si el usuario lo tenía
    // ajustado). El objetivo es llevar la pista AL TARGET desde su nivel
    // tal cual está ahora, no desde el gain=1.0 hipotético.
    const float oldGain = m_tracks[i].gain;
    float newGain = float(oldGain * gain);
    if (newGain < 0.05f)
      newGain = 0.05f;
    if (newGain > 8.0f)
      newGain = 8.0f;
    m_tracks[i].gain = newGain;
    emitRowChanged(i, {GainRole});
    ++affected;
    qDebug() << "[AutoLevel] Pista" << i << "rms=" << db << "dB ->"
             << "gain*" << gain << "nuevo=" << newGain;
  }
  return affected;
}

float TrackModel::bakeGainIntoSamples(int trackIndex) {
  if (!isValidIndex(trackIndex))
    return 1.0f;
  float oldGain;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    oldGain = t.gain;
    if (std::abs(oldGain - 1.0f) < 1e-6f)
      return 1.0f; // nada que hacer

    // Multiplicar samples de todos los sources por oldGain.
    for (auto &src : t.sources) {
      detachSamples(src, trackIndex);
      float *sData = src.samplesData();
      const qint64 nSamples = src.samplesSize();
      if (sData) {
        for (qint64 sIdx = 0; sIdx < nSamples; ++sIdx)
          sData[sIdx] *= oldGain;
      }
      // Recalcular peaks del source completo.
      const qint64 frames =
          src.channels > 0 ? src.samplesSize() / src.channels : 0;
      src.peaks.clear();
      updateSourcePeaksInRange(src, 0, frames);
      // Rebuild mipmap so the waveform reflects the new amplitudes.
      if (src.mipmap) {
        loadSourceMipmap(src);
      } else {
        src.mipmap = std::make_shared<AudioMipmap>();
        loadSourceMipmap(src);
      }
      src.isDirty = true;
    }
    t.gain = 1.0f;
    invalidateFlatCache(t);
  }
  emitRowChanged(trackIndex, {GainRole});
  emit trackPeaksUpdated(trackIndex);
  emit clipsChanged(trackIndex); // hace que la UI refresque el waveform
  return oldGain;
}

// ============================================================================
// ============================================================================
//  Truncate Silence
// ============================================================================
int TrackModel::truncateSilence(int trackIndex, float thresholdDb,
                                double minDurationSec, double truncateToSec) {
  if (!isValidIndex(trackIndex))
    return 0;

  // Obtener el flat cache para analizar niveles
  int totalFramesInt = 0, ch = 0, sr = 0;
  const float *data = trackSamplesData(trackIndex, &totalFramesInt, &ch, &sr);
  if (!data || totalFramesInt <= 0 || ch <= 0 || sr <= 0)
    return 0;

  const qint64 totalFrames = totalFramesInt;
  const float threshLin = std::pow(10.0f, thresholdDb / 20.0f);
  const qint64 minSilenceFrames = qint64(minDurationSec * sr);
  const qint64 truncateToFrames = qint64(truncateToSec * sr);

  // Paso 1: Detectar regiones de silencio
  struct SilenceRegion {
    qint64 start;
    qint64 end;
  };
  QVector<SilenceRegion> regions;

  bool inSilence = false;
  qint64 silenceStart = 0;

  for (qint64 f = 0; f < totalFrames; ++f) {
    float peak = 0.0f;
    for (int c = 0; c < ch; ++c) {
      float v = std::abs(data[f * ch + c]);
      if (v > peak)
        peak = v;
    }

    if (peak < threshLin) {
      if (!inSilence) {
        silenceStart = f;
        inSilence = true;
      }
    } else {
      if (inSilence) {
        const qint64 len = f - silenceStart;
        if (len >= minSilenceFrames) {
          regions.append({silenceStart, f});
        }
        inSilence = false;
      }
    }
  }
  // Silencio al final
  if (inSilence) {
    const qint64 len = totalFrames - silenceStart;
    if (len >= minSilenceFrames) {
      regions.append({silenceStart, totalFrames});
    }
  }

  if (regions.isEmpty())
    return 0;

  // Paso 2: Procesar regiones de atrás hacia adelante
  // Para cada región de silencio, calculamos cuánto recortar.
  // Si truncateToFrames > 0, dejamos esa cantidad de silencio.
  // Si truncateToFrames == 0, eliminamos todo el silencio.
  QMutexLocker lock(&m_bufMutex);
  Track &t = m_tracks[trackIndex];
  int processed = 0;

  // Trabajar de atrás hacia adelante para que los índices no se desplacen
  for (int r = regions.size() - 1; r >= 0; --r) {
    const SilenceRegion &reg = regions[r];
    const qint64 silLen = reg.end - reg.start;
    const qint64 keepFrames = std::min(silLen, truncateToFrames);
    const qint64 removeFrames = silLen - keepFrames;

    if (removeFrames <= 0)
      continue;

    // La región a eliminar empieza en reg.start + keepFrames
    // y tiene removeFrames de largo
    const qint64 cutStart = reg.start + keepFrames;
    const qint64 cutEnd = cutStart + removeFrames;

    // Encontrar qué clips caen en esta región y ajustarlos
    for (int ci = t.clips.size() - 1; ci >= 0; --ci) {
      Clip &c = t.clips[ci];
      const qint64 clipEnd = c.timelineStart + c.length;

      if (c.timelineStart >= cutEnd) {
        // Clip posterior: desplazar hacia atrás
        c.timelineStart -= removeFrames;
      } else if (clipEnd <= cutStart) {
        // Clip anterior: no afectado
      } else if (c.timelineStart >= cutStart && clipEnd <= cutEnd) {
        // Clip completamente dentro de la región: eliminar
        t.clips.remove(ci);
      } else if (c.timelineStart < cutStart && clipEnd > cutEnd) {
        // Clip cubre toda la región: acortar por el medio
        // Split: parte izquierda + parte derecha
        // Copia de c: conserva gain, muted y envolvente (antes se perdían).
        Clip right = c;
        {
          // Envolvente: x = segundos desde el inicio del clip; re-basar
          // igual que splitClipsAtLocked.
          const int esr = (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                              ? t.sources[c.sourceIdx].sampleRate
                              : 48000;
          const double cutSec = double(cutEnd - c.timelineStart) / esr;
          right.envelope.clear();
          for (const auto &node : c.envelope)
            if (node.x() >= cutSec)
              right.envelope.append(QPointF(node.x() - cutSec, node.y()));
        }
        right.sourceIdx = c.sourceIdx;
        right.timelineStart = cutStart; // se ajustará abajo
        right.sourceOffset = c.sourceOffset + (cutEnd - c.timelineStart);
        right.length = clipEnd - cutEnd;
        right.fadeOutLen = c.fadeOutLen;
        right.fadeInLen = 0;

        c.length = cutStart - c.timelineStart;
        c.fadeOutLen = 0;

        // El hueco [cutStart, cutEnd) se cierra: la parte derecha (que
        // empezaba en cutEnd) queda en cutStart. (Antes se restaba
        // removeFrames otra vez y solapaba con la parte izquierda.)
        t.clips.insert(ci + 1, right);
      } else if (c.timelineStart < cutStart && clipEnd > cutStart) {
        // Clip empieza antes, termina dentro: truncar por la derecha
        c.length = cutStart - c.timelineStart;
        c.fadeOutLen = std::min(c.fadeOutLen, c.length);
      } else if (c.timelineStart < cutEnd && clipEnd > cutEnd) {
        // Clip empieza dentro, termina después: truncar por la izquierda
        const qint64 trimLeft = cutEnd - c.timelineStart;
        c.sourceOffset += trimLeft;
        c.length -= trimLeft;
        // Empezaba en cutEnd tras el recorte; al cerrar el hueco queda en
        // cutStart (antes se restaba removeFrames dos veces).
        c.timelineStart = cutStart;
        c.fadeInLen = std::min(c.fadeInLen, c.length);
        shiftClipEnvelope(c, trimLeft,
                          (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                              ? t.sources[c.sourceIdx].sampleRate : sr);
      }
    }

    processed++;
  }

  // Reordenar clips
  std::sort(t.clips.begin(), t.clips.end(), [](const Clip &a, const Clip &b) {
    return a.timelineStart < b.timelineStart;
  });

  invalidateFlatCache(t);
  lock.unlock();

  emit clipsChanged(trackIndex);
  emit trackPeaksUpdated(trackIndex);
  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});

  qDebug() << "[TruncateSilence] Procesadas" << processed << "regiones en pista"
           << trackIndex;
  return processed;
}

//  Guardar/restaurar estado completo de audio de una pista (para undo)
// ============================================================================

QVariant TrackModel::saveTrackAudioState(int trackIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return QVariant();
  const Track &t = m_tracks[trackIndex];

  TrackAudioState state;
  state.sources = t.sources; // QVector implicit sharing copy (O(1))
  state.clips = t.clips;     // QVector implicit sharing copy (O(1))

  return QVariant::fromValue(state);
}

void TrackModel::restoreTrackAudioState(int trackIndex,
                                        const QVariant &stateVar) {
  if (!isValidIndex(trackIndex) || !stateVar.canConvert<TrackAudioState>())
    return;
  const TrackAudioState state = stateVar.value<TrackAudioState>();

  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    // Cancelar noise reductions en curso sobre esta pista (estado actual o
    // restaurado): un resultado tardío no debe pisar el estado de undo.
    if (!m_pendingNoiseReduce.isEmpty()) {
      QSet<quintptr> keys;
      for (const auto &src : t.sources)
        keys.insert(bufferIdentity(src).key);
      for (const auto &src : state.sources)
        keys.insert(bufferIdentity(src).key);
      for (auto it = m_pendingNoiseReduce.begin(); it != m_pendingNoiseReduce.end();) {
        if (keys.contains(it.value()))
          it = m_pendingNoiseReduce.erase(it);
        else
          ++it;
      }
    }
    t.sources = state.sources; // QVector implicit sharing assignment (O(1))
    t.clips = state.clips;     // QVector implicit sharing assignment (O(1))
    t.recordingClipIdx = -1;
    invalidateFlatCache(t);
  }

  emitRowChanged(trackIndex, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(trackIndex);
  emit clipsChanged(trackIndex);
}

//  Importar archivo de audio (arrastrar WAV/MP3 a una pista)
// ============================================================================

// ============================================================================
//  Noise Reduction — sustracción espectral tipo Audacity
// ============================================================================

// FFT radix-2 in-place (mismo que DeNoiserEffect)
static void nrFFT(float *re, float *im, int n, bool inverse) {
  int j = 0;
  for (int i = 1; i < n - 1; ++i) {
    int bit = n >> 1;
    while (j & bit) {
      j ^= bit;
      bit >>= 1;
    }
    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }
  const float sign = inverse ? 1.0f : -1.0f;
  for (int len = 2; len <= n; len <<= 1) {
    const float ang = sign * 2.0f * float(M_PI) / len;
    const float wRe = std::cos(ang), wIm = std::sin(ang);
    for (int i = 0; i < n; i += len) {
      float curRe = 1.0f, curIm = 0.0f;
      for (int k = 0; k < len / 2; ++k) {
        int u = i + k, v = i + k + len / 2;
        float tRe = curRe * re[v] - curIm * im[v];
        float tIm = curRe * im[v] + curIm * re[v];
        re[v] = re[u] - tRe;
        im[v] = im[u] - tIm;
        re[u] += tRe;
        im[u] += tIm;
        float newCurRe = curRe * wRe - curIm * wIm;
        curIm = curRe * wIm + curIm * wRe;
        curRe = newCurRe;
      }
    }
  }
  if (inverse) {
    for (int i = 0; i < n; ++i) {
      re[i] /= n;
      im[i] /= n;
    }
  }
}

bool TrackModel::noiseProfileCapture(int trackIndex, int clipIndex,
                                     double startSec, double endSec) {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return false;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return false;
  const AudioSource &src = t.sources[c.sourceIdx];
  const int ch = src.channels;
  const int sr = src.sampleRate;
  if (ch <= 0 || sr <= 0)
    return false;

  // Rango en frames
  qint64 frameStart = qint64(startSec * sr);
  qint64 frameEnd = qint64(endSec * sr);
  if (frameEnd <= frameStart) {
    // Por defecto: primeros 0.5 segundos del clip
    frameStart = 0;
    frameEnd = std::min<qint64>(qint64(0.5 * sr), c.length);
  }
  frameStart = std::clamp<qint64>(frameStart, 0, c.length);
  frameEnd = std::clamp<qint64>(frameEnd, frameStart, c.length);

  const qint64 regionLen = frameEnd - frameStart;
  if (regionLen < NR_FFT_SIZE)
    return false;

  // Ventana Hann
  QVector<float> window(NR_FFT_SIZE);
  for (int i = 0; i < NR_FFT_SIZE; ++i)
    window[i] = 0.5f * (1.0f - std::cos(2.0f * float(M_PI) * i / NR_FFT_SIZE));

  // Acumular magnitudes espectrales promedio
  const int bins = NR_FFT_SIZE / 2 + 1;
  m_noiseProfile.fill(0.0f, bins);
  int numWindows = 0;

  QVector<float> re(NR_FFT_SIZE), im(NR_FFT_SIZE);
  const int hop = NR_FFT_SIZE / 2;

  for (qint64 pos = frameStart; pos + NR_FFT_SIZE <= frameEnd; pos += hop) {
    // Mezclar canales a mono + ventana
    const float *sData = src.samplesConstData();
    for (int i = 0; i < NR_FFT_SIZE; ++i) {
      const qint64 sIdx = (c.sourceOffset + pos + i) * ch;
      float mono = 0.0f;
      for (int ci = 0; ci < ch; ++ci)
        mono += sData[sIdx + ci];
      mono /= ch;
      re[i] = mono * window[i];
      im[i] = 0.0f;
    }

    nrFFT(re.data(), im.data(), NR_FFT_SIZE, false);

    for (int b = 0; b < bins; ++b) {
      float mag = std::sqrt(re[b] * re[b] + im[b] * im[b]);
      m_noiseProfile[b] += mag;
    }
    numWindows++;
  }

  if (numWindows > 0) {
    for (int b = 0; b < bins; ++b)
      m_noiseProfile[b] /= numWindows;
    emit noiseProfileChanged();
  }

  qDebug() << "[NoiseReduction] Perfil capturado:" << numWindows
           << "ventanas de" << NR_FFT_SIZE << "muestras";
  return true;
}

QVariantList TrackModel::noiseProfileMagnitudes() const {
  QVariantList res;
  for (int b = 0; b < m_noiseProfile.size(); b += 4)
    res.append(m_noiseProfile[b]);
  return res;
}

bool TrackModel::noiseReduce(int trackIndex, int clipIndex, float reductionDb,
                             float sensitivity) {
  if (m_noiseProfile.isEmpty())
    return false;

  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return false;
  const Clip &c = t.clips[clipIndex];
  if (c.sourceIdx < 0 || c.sourceIdx >= t.sources.size())
    return false;
  AudioSource &src = t.sources[c.sourceIdx];
  const int ch = src.channels;
  const int sr = src.sampleRate;
  if (ch <= 0 || sr <= 0)
    return false;

  const int bins = NR_FFT_SIZE / 2 + 1;
  if (m_noiseProfile.size() != bins)
    return false;

  // Copy data required for background processing
  QVector<float> samplesCopy;
  if (src.isMmapped()) {
    samplesCopy.resize(src.samplesSize());
    std::memcpy(samplesCopy.data(), src.samplesConstData(), src.samplesSize() * sizeof(float));
  } else {
    samplesCopy = src.samplesVec();
  }
  QVector<float> noiseProfileCopy = m_noiseProfile;
  const qint64 sourceOffset = c.sourceOffset;
  const qint64 clipLength = c.length;
  const int sourceIdx = c.sourceIdx;
  // Identidad del buffer de entrada: el resultado solo se aplica si el
  // source sigue usando ese mismo buffer (no se deshizo / editó / borró).
  const BufferIdentity ident = bufferIdentity(src);
  const quint64 requestId = ++m_noiseReduceSeq;
  m_pendingNoiseReduce.insert(requestId, ident.key);

  lock.unlock(); // Release mutex before launching the background thread

  QPointer<TrackModel> weakThis(this);

  (void) QtConcurrent::run([weakThis, trackIndex, sourceIdx, ident, requestId,
                            samplesCopy = std::move(samplesCopy),
                            noiseProfileCopy = std::move(noiseProfileCopy), ch, sr, bins,
                            sourceOffset, clipLength, reductionDb, sensitivity]() mutable {
      const float reductionLin = std::pow(10.0f, -reductionDb / 20.0f);
      const float sensitivityMul = std::pow(10.0f, sensitivity / 20.0f);

      // Hann Window
      QVector<float> window(NR_FFT_SIZE);
      for (int i = 0; i < NR_FFT_SIZE; ++i)
        window[i] = 0.5f * (1.0f - std::cos(2.0f * float(M_PI) * i / NR_FFT_SIZE));

      const int hop = NR_FFT_SIZE / 2;
      QVector<float> re(NR_FFT_SIZE), im(NR_FFT_SIZE);
      const qint64 totalSrcFrames = ch > 0 ? samplesCopy.size() / ch : 0;

      // Output overlap-add buffer per channel
      QVector<QVector<float>> outBuf(ch);
      for (int ci = 0; ci < ch; ++ci)
        outBuf[ci].fill(0.0f, int(clipLength) + NR_FFT_SIZE);

      // Process channels
      for (int ci = 0; ci < ch; ++ci) {
        for (qint64 pos = 0; pos + NR_FFT_SIZE <= clipLength; pos += hop) {
          for (int i = 0; i < NR_FFT_SIZE; ++i) {
            const qint64 sIdx = sourceOffset + pos + i;
            if (sIdx < totalSrcFrames)
              re[i] = samplesCopy[sIdx * ch + ci] * window[i];
            else
              re[i] = 0.0f;
            im[i] = 0.0f;
          }

          // FFT
          nrFFT(re.data(), im.data(), NR_FFT_SIZE, false);

          // Spectral Subtraction
          for (int b = 0; b < bins; ++b) {
            float mag = std::sqrt(re[b] * re[b] + im[b] * im[b]);
            float phase_re = (mag > 1e-10f) ? re[b] / mag : 0.0f;
            float phase_im = (mag > 1e-10f) ? im[b] / mag : 0.0f;

            float noiseThresh = noiseProfileCopy[b] * sensitivityMul;
            float newMag = (mag < noiseThresh) ? (mag * reductionLin) : std::max(0.0f, mag - noiseProfileCopy[b]);

            re[b] = newMag * phase_re;
            im[b] = newMag * phase_im;

            if (b > 0 && b < NR_FFT_SIZE / 2) {
              re[NR_FFT_SIZE - b] = newMag * phase_re;
              im[NR_FFT_SIZE - b] = -newMag * phase_im;
            }
          }

          // IFFT
          nrFFT(re.data(), im.data(), NR_FFT_SIZE, true);

          for (int i = 0; i < NR_FFT_SIZE; ++i) {
            if (pos + i < clipLength + NR_FFT_SIZE)
              outBuf[ci][int(pos + i)] += re[i] * window[i] * (2.0f / NR_FFT_SIZE);
          }
        }

        for (qint64 i = 0; i < clipLength; ++i) {
          const qint64 sIdx = (sourceOffset + i) * ch + ci;
          if (sIdx < samplesCopy.size())
            samplesCopy[int(sIdx)] = outBuf[ci][int(i)];
        }
      }

      // Background process completed. Commit changes on main UI thread.
      QMetaObject::invokeMethod(weakThis.data(), [weakThis, trackIndex, sourceIdx, ident, requestId, samplesCopy = std::move(samplesCopy), reductionDb, sensitivity]() mutable {
          if (!weakThis) return;
          QMutexLocker mainLock(&weakThis->m_bufMutex);
          // Cancelada (undo antes de terminar) o reemplazada.
          if (!weakThis->m_pendingNoiseReduce.remove(requestId))
              return;
          int ti = -1, si = -1;
          if (!weakThis->findSourceByIdentity(ident, trackIndex, sourceIdx, ti, si)) {
              qDebug() << "[NoiseReduction] Resultado descartado: el audio cambió durante el proceso";
              return;
          }
          Track &t = weakThis->m_tracks[ti];
          AudioSource &src = t.sources[si];
          if (src.samplesSize() != samplesCopy.size())
              return;
          src.mmapBuffer.reset(); // Ahora reside en heap
          src.samples = std::make_shared<QVector<float>>(std::move(samplesCopy));
          src.isDirty = true;
          // El mipmap y la caché RNNoise anteriores pueden estar compartidos
          // con snapshots de undo: no modificarlos, sustituirlos.
          src.mipmap = std::make_shared<AudioMipmap>();
          const bool hadRnn = bool(src.processedSamples);
          src.processedSamples.reset();

          const qint64 frames = src.channels > 0 ? src.samplesSize() / src.channels : 0;
          src.peaks.clear();
          weakThis->updateSourcePeaksInRange(src, 0, frames);

          src.mipmap->loadFromVector(src.samplesVec(), src.channels, src.sampleRate);
          weakThis->invalidateFlatCache(t);

          mainLock.unlock();
          if (hadRnn)
              QMetaObject::invokeMethod(weakThis.data(), "checkRNNoiseProcessing",
                                        Qt::QueuedConnection, Q_ARG(int, ti));
          emit weakThis->trackPeaksUpdated(ti);
          emit weakThis->clipsChanged(ti);

          qDebug() << "[NoiseReduction] Applied in background successfully. Reduction:"
                   << reductionDb << "dB, Sensitivity:" << sensitivity;
      });
  });

  return true;
}

static QString findFfmpegExecutable() {
  QString ffmpegPath = QCoreApplication::applicationDirPath() + "/ffmpeg";
#ifdef Q_OS_WIN
  ffmpegPath += ".exe";
#endif
  if (QFile::exists(ffmpegPath)) {
    return ffmpegPath;
  }

#ifdef Q_OS_MAC
  const QStringList macPaths = {
      "/opt/homebrew/bin/ffmpeg",
      "/usr/local/bin/ffmpeg",
      "/opt/local/bin/ffmpeg"
  };
  for (const QString &path : macPaths) {
    if (QFile::exists(path)) {
      return path;
    }
  }
#endif

  return QStandardPaths::findExecutable("ffmpeg");
}

#if defined(Q_OS_MAC) || defined(HAVE_COREAUDIO)
static bool readAudioFile_CoreAudio(const QString &path, QVector<float> &outSamples,
                                    int &outSampleRate, int &outChannels) {
  CFURLRef fileURL = QUrl::fromLocalFile(path).toCFURL();
  if (!fileURL) return false;

  ExtAudioFileRef audioFile = nullptr;
  OSStatus status = ExtAudioFileOpenURL(fileURL, &audioFile);
  CFRelease(fileURL);

  if (status != noErr || !audioFile) {
    qWarning() << "[CoreAudio] ExtAudioFileOpenURL falló para:" << path << "status:" << status;
    return false;
  }

  AudioStreamBasicDescription fileFormat;
  UInt32 propSize = sizeof(fileFormat);
  status = ExtAudioFileGetProperty(audioFile, kExtAudioFileProperty_FileDataFormat, &propSize, &fileFormat);
  if (status != noErr) {
    qWarning() << "[CoreAudio] ExtAudioFileGetProperty FileDataFormat falló:" << status;
    ExtAudioFileDispose(audioFile);
    return false;
  }

  outSampleRate = (fileFormat.mSampleRate > 0) ? int(fileFormat.mSampleRate) : 48000;
  outChannels = (fileFormat.mChannelsPerFrame > 0) ? int(fileFormat.mChannelsPerFrame) : 2;

  AudioStreamBasicDescription clientFormat = {};
  clientFormat.mSampleRate = outSampleRate;
  clientFormat.mFormatID = kAudioFormatLinearPCM;
  clientFormat.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  clientFormat.mBitsPerChannel = 32;
  clientFormat.mChannelsPerFrame = outChannels;
  clientFormat.mBytesPerFrame = 4 * outChannels;
  clientFormat.mFramesPerPacket = 1;
  clientFormat.mBytesPerPacket = clientFormat.mBytesPerFrame;

  status = ExtAudioFileSetProperty(audioFile, kExtAudioFileProperty_ClientDataFormat,
                                   sizeof(clientFormat), &clientFormat);
  if (status != noErr) {
    qWarning() << "[CoreAudio] ExtAudioFileSetProperty ClientDataFormat falló:" << status;
    ExtAudioFileDispose(audioFile);
    return false;
  }

  SInt64 totalFrames = 0;
  propSize = sizeof(totalFrames);
  status = ExtAudioFileGetProperty(audioFile, kExtAudioFileProperty_FileLengthFrames,
                                   &propSize, &totalFrames);
  if (status != noErr || totalFrames <= 0) {
    qWarning() << "[CoreAudio] ExtAudioFileGetProperty FileLengthFrames falló:" << status << "totalFrames:" << totalFrames;
    ExtAudioFileDispose(audioFile);
    return false;
  }

  outSamples.resize(totalFrames * outChannels);

  constexpr UInt32 CHUNK_FRAMES = 32768;
  UInt32 framesReadTotal = 0;

  AudioBufferList bufferList;
  bufferList.mNumberBuffers = 1;
  bufferList.mBuffers[0].mNumberChannels = outChannels;

  while (framesReadTotal < UInt32(totalFrames)) {
    UInt32 framesToRead = std::min(CHUNK_FRAMES, UInt32(totalFrames) - framesReadTotal);
    bufferList.mBuffers[0].mDataByteSize = framesToRead * outChannels * sizeof(float);
    bufferList.mBuffers[0].mData = outSamples.data() + (framesReadTotal * outChannels);

    UInt32 framesReadThisChunk = framesToRead;
    status = ExtAudioFileRead(audioFile, &framesReadThisChunk, &bufferList);
    if (status != noErr) {
      qWarning() << "[CoreAudio] Error leyendo frames:" << status;
      break;
    }
    if (framesReadThisChunk == 0) break;
    framesReadTotal += framesReadThisChunk;
  }

  ExtAudioFileDispose(audioFile);

  if (framesReadTotal == 0) {
    qWarning() << "[CoreAudio] 0 frames leídos.";
    return false;
  }

  outSamples.resize(framesReadTotal * outChannels);
  qDebug() << "[CoreAudio] Decodificado exitoso:" << framesReadTotal << "frames ("
           << outChannels << "ch," << outSampleRate << "Hz) de:" << path;
  return true;
}
#endif

// Lee un WAV float32 o PCM int16/int24 a float. Simple, en el mismo módulo
// para evitar dependencia cruzada con ProjectIO.
static bool readAudioFile_WAV(const QString &path, QVector<float> &outSamples,
                              int &outSampleRate, int &outChannels) {
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly)) {
    qWarning() << "[WAV] No se pudo abrir:" << path;
    return false;
  }
  if (f.read(4) != "RIFF") {
    qWarning() << "[WAV] No es RIFF:" << path;
    return false;
  }
  f.read(4); // size
  if (f.read(4) != "WAVE") {
    qWarning() << "[WAV] No es WAVE:" << path;
    return false;
  }

  QDataStream ds(&f);
  ds.setByteOrder(QDataStream::LittleEndian);

  quint16 audioFormat = 0, channels = 0, bitsPerSample = 0;
  quint32 sampleRate = 0;
  qint64 dataOffset = -1;
  qint64 dataSize = 0; // qint64 para soportar archivos grandes

  while (!f.atEnd()) {
    QByteArray id = f.read(4);
    if (id.size() < 4)
      break;
    quint32 sz = 0;
    ds >> sz;
    if (id == "fmt ") {
      ds >> audioFormat;
      quint16 ch;
      ds >> ch;
      channels = ch;
      ds >> sampleRate;
      quint32 br;
      ds >> br;
      quint16 ba;
      ds >> ba;
      ds >> bitsPerSample;
      // WAVE_FORMAT_EXTENSIBLE (0xFFFE): leer el sub-format GUID
      // Los primeros 2 bytes del GUID son el formato real.
      if (audioFormat == 0xFFFE && sz >= 40) {
        // cbSize(2) + validBits(2) + channelMask(4) = 8 bytes
        quint16 cbSize;
        ds >> cbSize;
        quint16 validBits;
        ds >> validBits;
        quint32 channelMask;
        ds >> channelMask;
        quint16 subFormat;
        ds >> subFormat;
        // Usar el sub-format como audioFormat real
        audioFormat = subFormat;
        qDebug() << "[WAV] EXTENSIBLE subFormat:" << subFormat
                 << "validBits:" << validBits;
        // Saltar el resto del GUID (14 bytes) y cualquier extra
        qint64 remaining = sz - 40;
        if (remaining > 0)
          f.read(remaining);
      } else if (sz > 16) {
        f.read(sz - 16);
      }
    } else if (id == "data") {
      dataSize = sz;
      // Si sz == 0xFFFFFFFF, el data chunk ocupa el resto del archivo
      if (sz == 0xFFFFFFFF)
        dataSize = f.size() - f.pos();
      dataOffset = f.pos();
      break; // No seekear más allá del data chunk
    } else {
      f.read(sz);
      if (sz & 1)
        f.read(1);
    }
  }

  qDebug() << "[WAV] format:" << audioFormat << "channels:" << channels
           << "sr:" << sampleRate << "bps:" << bitsPerSample
           << "dataOffset:" << dataOffset << "dataSize:" << dataSize;

  if (dataOffset < 0 || channels == 0) {
    qWarning() << "[WAV] Cabecera inválida";
    return false;
  }
  outSampleRate = int(sampleRate);
  outChannels = int(channels);

  f.seek(dataOffset);
  const int bps = bitsPerSample / 8;
  const qint64 frames = dataSize / (bps * channels);
  outSamples.resize(frames * channels);

  qDebug() << "[WAV] frames:" << frames
           << "total samples:" << (frames * channels);

  if (audioFormat == 3 && bitsPerSample == 32) {
    // IEEE Float 32
    f.read(reinterpret_cast<char *>(outSamples.data()), dataSize);
    return true;
  }
  if (audioFormat == 1 && bitsPerSample == 16) {
    QByteArray raw = f.read(dataSize);
    const qint16 *p = reinterpret_cast<const qint16 *>(raw.constData());
    const qint64 n = frames * channels;
    for (qint64 i = 0; i < n; ++i) {
      outSamples[i] = float(p[i]) / 32768.0f;
    }
    return true;
  }
  if (audioFormat == 1 && bitsPerSample == 24) {
    QByteArray raw = f.read(dataSize);
    const unsigned char *p =
        reinterpret_cast<const unsigned char *>(raw.constData());
    const qint64 n = frames * channels;
    for (qint64 i = 0; i < n; ++i) {
      const qint32 v = (p[i * 3] | (p[i * 3 + 1] << 8) | (p[i * 3 + 2] << 16))
                       << 8;
      outSamples[i] = float(v >> 8) / 8388608.0f;
    }
    return true;
  }
  qWarning() << "[WAV] Formato no soportado: audioFormat=" << audioFormat
             << "bitsPerSample=" << bitsPerSample;
  return false;
}

bool TrackModel::importAudioFile(int trackIndex, const QString &filePath,
                                 double timelineStartSec) {
  // Resolver el path: puede venir como URL (file:///...) desde QML o como
  // path absoluto. QUrl::toLocalFile() maneja ambos casos y decodifica
  // caracteres URL-encoded (%20, %C3%B1, etc.) automáticamente.
  QString resolvedPath = filePath;
  const QUrl url(filePath);
  if (url.isLocalFile()) {
    resolvedPath = url.toLocalFile();
  }

  qDebug() << "[Import] importAudioFile (async started):" << resolvedPath
           << "(original:" << filePath << ")"
           << "track=" << trackIndex << "pos=" << timelineStartSec;

  if (!isValidIndex(trackIndex)) {
    qWarning() << "[Import] Índice de pista inválido:" << trackIndex;
    return false;
  }
  if (!QFileInfo(resolvedPath).isFile()) {
    qWarning() << "[Import] Archivo no encontrado:" << resolvedPath;
    return false;
  }

  QPointer<TrackModel> weakThis(this);
  const QString fileName = QFileInfo(resolvedPath).fileName();
  emit importStarted(fileName);

  (void) QtConcurrent::run([weakThis, trackIndex, resolvedPath, timelineStartSec, fileName]() {
    // Un solo import pesado a la vez: decodificar varias horas de audio en paralelo agota la memoria.
    static QMutex importMutex;
    QMutexLocker importLock(&importMutex);

    auto fail = [&](const QString &reason) {
      qWarning() << "[Import] FALLO" << fileName << ":" << reason;
      if (weakThis)
        QMetaObject::invokeMethod(weakThis.data(), [weakThis, fileName, reason]() {
          if (weakThis) emit weakThis->importFinished(fileName, false, reason);
        }, Qt::QueuedConnection);
    };

    QVector<float> samples;
    int sr = 48000, ch = 2;
    bool ok = false;

    const QString ext = QFileInfo(resolvedPath).suffix().toLower();

    if (ext == "wav" || ext == "wave") {
      ok = readAudioFile_WAV(resolvedPath, samples, sr, ch);
    }

#if defined(Q_OS_MAC) || defined(HAVE_COREAUDIO)
    if (!ok) {
      ok = readAudioFile_CoreAudio(resolvedPath, samples, sr, ch);
    }
#endif

    // Fallback: si falla WAV nativo o no es WAV, usar ffmpeg para decodificar
    // a un WAV temporal estéreo 48kHz (en la carpeta de trabajo del disco, NO en /tmp) y leerlo.
    if (!ok) {
      const QString ffmpegPath = findFfmpegExecutable();
      if (ffmpegPath.isEmpty()) {
        fail(QObject::tr("No se pudo leer el archivo como WAV y ffmpeg no está instalado para convertirlo."));
        return;
      }

      const QString tmpPath = KutScratch::uniqueFile(QStringLiteral("import"), QStringLiteral("wav"));
      const qint64 freeB = KutScratch::freeBytes();
      if (freeB >= 0 && freeB < (3LL << 30)) {
        fail(QObject::tr("Queda poco espacio libre en disco (%1 MB) para convertir el audio. Libera espacio e inténtalo de nuevo.")
                 .arg(freeB >> 20));
        return;
      }

      QProcess ffmpeg;
      QStringList args;
      args << "-hide_banner" << "-y"
           << "-i" << resolvedPath << "-f" << "wav"
           << "-acodec" << "pcm_s16le"
           << "-ar" << "48000"
           << "-ac" << "2" << tmpPath;

      ffmpeg.start(ffmpegPath, args);

      if (!ffmpeg.waitForStarted(5000)) {
        fail(QObject::tr("ffmpeg no arrancó: %1").arg(ffmpeg.errorString()));
        QFile::remove(tmpPath);
        return;
      }
      if (!ffmpeg.waitForFinished(60 * 60 * 1000)) { // hasta 1 h para grabaciones muy largas
        ffmpeg.kill();
        fail(QObject::tr("La conversión con ffmpeg tardó demasiado y se canceló."));
        QFile::remove(tmpPath);
        return;
      }
      if (ffmpeg.exitCode() != 0) {
        const QString err = QString::fromUtf8(ffmpeg.readAllStandardError()).trimmed().split('\n').last();
        fail(QObject::tr("ffmpeg no pudo convertir el archivo (código %1). %2").arg(ffmpeg.exitCode()).arg(err));
        QFile::remove(tmpPath);
        return;
      }

      ok = readAudioFile_WAV(tmpPath, samples, sr, ch);
      QFile::remove(tmpPath);
    }

    if (!ok || samples.isEmpty() || ch <= 0) {
      fail(QObject::tr("No se pudo decodificar el archivo de audio."));
      return;
    }

    // Forzar sample rate interno = 48000.
    constexpr int TARGET_SR = 48000;
    if (sr != TARGET_SR) {
#ifdef HAVE_SAMPLERATE
      const qint64 srcFrames = samples.size() / ch;
      const double ratio = double(TARGET_SR) / double(sr);
      const qint64 dstFrames = qint64(srcFrames * ratio) + 4;
      QVector<float> resampled(dstFrames * ch);

      SRC_DATA data;
      data.data_in = samples.constData();
      data.input_frames = srcFrames;
      data.data_out = resampled.data();
      data.output_frames = dstFrames;
      data.src_ratio = ratio;
      data.end_of_input = 1;

      const int err = src_simple(&data, SRC_SINC_MEDIUM_QUALITY, ch);
      if (err != 0) {
        fail(QObject::tr("No se pudo convertir la frecuencia de muestreo: %1").arg(QString::fromUtf8(src_strerror(err))));
        return;
      }
      resampled.resize(data.output_frames_gen * ch);
      samples = std::move(resampled);
      sr = TARGET_SR;
#else
      qWarning() << "[Import] Archivo a" << sr
                 << "Hz pero libsamplerate no disponible. Usando resample lineal de fallback.";
      const qint64 srcFrames = samples.size() / ch;
      const double ratio = double(TARGET_SR) / double(sr);
      const qint64 dstFrames = qint64(srcFrames * ratio);
      QVector<float> resampled(dstFrames * ch);

      for (qint64 i = 0; i < dstFrames; ++i) {
          const double srcPos = double(i) / ratio;
          const qint64 idx1 = qint64(std::floor(srcPos));
          const qint64 idx2 = std::min(idx1 + 1, srcFrames - 1);
          const float frac = float(srcPos - idx1);

          for (int c = 0; c < ch; ++c) {
              float s1 = samples[idx1 * ch + c];
              float s2 = samples[idx2 * ch + c];
              resampled[i * ch + c] = s1 * (1.0f - frac) + s2 * frac;
          }
      }
      samples = std::move(resampled);
      sr = TARGET_SR;
#endif
    }

    // Importación completada en background. Actualizar en el hilo principal.
    if (weakThis) {
      QMetaObject::invokeMethod(weakThis.data(), [weakThis, trackIndex, samples = std::move(samples), sr, ch, timelineStartSec, resolvedPath]() mutable {
        if (!weakThis) return;
        if (!weakThis->isValidIndex(trackIndex)) {
          qWarning() << "[Import] La pista destino ya no es válida:" << trackIndex;
          emit weakThis->importFinished(QFileInfo(resolvedPath).fileName(), false,
                                        tr("La pista de destino ya no existe."));
          return;
        }

        const qint64 frames = samples.size() / ch;
        const int srcIdx = weakThis->addSourceToTrack(trackIndex, std::move(samples), sr, ch);
        if (srcIdx < 0) {
          emit weakThis->importFinished(QFileInfo(resolvedPath).fileName(), false,
                                        tr("No se pudo añadir el audio a la pista."));
          return;
        }

        const qint64 tlStart = qint64(std::max(0.0, timelineStartSec) * sr);
        weakThis->addClipRaw(trackIndex, srcIdx, tlStart, 0, frames);

        {
          QMutexLocker lock(&weakThis->m_bufMutex);
          Track &trRef = weakThis->m_tracks[trackIndex];
          const QString baseName = QFileInfo(resolvedPath).completeBaseName().trimmed();
          if (!baseName.isEmpty()) {
            if (srcIdx >= 0 && srcIdx < trRef.sources.size()) {
              trRef.sources[srcIdx].name = baseName;
            }
            const QString curName = trRef.name.trimmed();
            if (curName.isEmpty() || curName.startsWith(QLatin1String("Audio #")) || curName.startsWith(QLatin1String("Pista "))) {
              trRef.name = baseName;
              const QModelIndex mi = weakThis->index(trackIndex);
              lock.unlock();
              emit weakThis->dataChanged(mi, mi, {NameRole});
            } else {
              lock.unlock();
            }
            emit weakThis->clipsChanged(trackIndex);
          }
        }

        emit weakThis->importFinished(QFileInfo(resolvedPath).fileName(), true, QString());
        qDebug() << "[Import] Importado de forma asíncrona:" << QFileInfo(resolvedPath).fileName()
                 << "(" << frames << "frames," << ch << "ch," << sr << "Hz ) en pista"
                 << trackIndex;
      }, Qt::QueuedConnection);
    }
  });

  return true;
}

// ============================================================================
//  Fades por clip
// ============================================================================
void TrackModel::setClipFades(int trackIndex, int clipIndex, double fadeInSec,
                              double fadeOutSec) {
  if (!isValidIndex(trackIndex))
    return;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex < 0 || clipIndex >= t.clips.size())
      return;
    Clip &c = t.clips[clipIndex];
    const int sr = t.sources.isEmpty() ? 48000 : t.sources.first().sampleRate;
    qint64 inLen = qint64(std::max(0.0, fadeInSec) * sr);
    qint64 outLen = qint64(std::max(0.0, fadeOutSec) * sr);
    // Clamp conjunto a la longitud del clip.
    if (inLen + outLen > c.length) {
      // Priorizar fadeIn si ambos piden más de lo que cabe.
      if (inLen > c.length)
        inLen = c.length;
      outLen = std::max<qint64>(0, c.length - inLen);
    }
    c.fadeInLen = inLen;
    c.fadeOutLen = outLen;
    invalidateFlatCache(t);
  }
  emit clipsChanged(trackIndex);
  emit trackPeaksUpdated(trackIndex);
}

void TrackModel::setClipGain(int trackIndex, int clipIndex, float gain) {
  if (!isValidIndex(trackIndex))
    return;
  bool changed = false;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex < 0 || clipIndex >= t.clips.size())
      return;
    Clip &c = t.clips[clipIndex];
    if (gain < 0.0f)
      gain = 0.0f;
    if (std::abs(c.gain - gain) > 1e-4) {
      c.gain = gain;
      changed = true;
      invalidateFlatCache(t);
    }
  }
  if (changed) {
    emit clipGainChanged(trackIndex, clipIndex);
  }
}

void TrackModel::setClipMuted(int trackIndex, int clipIndex, bool muted) {
  if (!isValidIndex(trackIndex))
    return;
  bool changed = false;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex < 0 || clipIndex >= t.clips.size())
      return;
    Clip &c = t.clips[clipIndex];
    if (c.muted != muted) {
      c.muted = muted;
      changed = true;
      invalidateFlatCache(t);
    }
  }
  if (changed) {
    emit clipGainChanged(trackIndex, clipIndex);
  }
}

bool TrackModel::clipMuted(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return false;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return false;
  return t.clips[clipIndex].muted;
}

void TrackModel::addEnvelopeNode(int trackIndex, int clipIndex, double timeSec,
                                 float gain, bool autoAnchors) {
  if (!isValidIndex(trackIndex))
    return;
  bool changed = false;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex >= 0 && clipIndex < t.clips.size()) {
      Clip &c = t.clips[clipIndex];

      // ── Auto-insert boundary nodes on first envelope point ──
      // When the envelope is empty, always insert start and end anchor
      // nodes so the user has a complete shape to work with.
      // If fades exist, convert them into the boundary shape.
      // If no fades, insert flat gain anchors at start and end.
      if (autoAnchors && c.envelope.isEmpty()) {
        const int srcIdx = c.sourceIdx;
        const double sr = (srcIdx >= 0 && srcIdx < t.sources.size())
                              ? double(t.sources[srcIdx].sampleRate)
                              : 48000.0;
        const double clipLenSec = double(c.length) / sr;
        const double fadeInSec = double(c.fadeInLen) / sr;
        const double fadeOutSec = double(c.fadeOutLen) / sr;
        const float clipGain = c.gain;

        // Start of clip
        if (fadeInSec > 0) {
          c.envelope.append(QPointF(0.0, 0.0));
          c.envelope.append(QPointF(fadeInSec, clipGain));
        } else {
          c.envelope.append(QPointF(0.0, clipGain));
        }

        // End of clip
        if (fadeOutSec > 0) {
          c.envelope.append(QPointF(clipLenSec - fadeOutSec, clipGain));
          c.envelope.append(QPointF(clipLenSec, 0.0));
        } else {
          c.envelope.append(QPointF(clipLenSec, clipGain));
        }

        // Clear the fades since envelope now handles them
        c.fadeInLen = 0;
        c.fadeOutLen = 0;
      }

      QPointF pt(timeSec, gain);
      auto it = std::lower_bound(
          c.envelope.begin(), c.envelope.end(), pt,
          [](const QPointF &a, const QPointF &b) { return a.x() < b.x(); });
      c.envelope.insert(it, pt);
      changed = true;
      invalidateFlatCache(t);
    }
  }
  if (changed) {
    emit clipsChanged(trackIndex);
  }
}

void TrackModel::removeEnvelopeNode(int trackIndex, int clipIndex,
                                    int nodeIndex) {
  if (!isValidIndex(trackIndex))
    return;
  bool changed = false;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex >= 0 && clipIndex < t.clips.size()) {
      Clip &c = t.clips[clipIndex];
      if (nodeIndex >= 0 && nodeIndex < c.envelope.size()) {
        c.envelope.remove(nodeIndex);
        changed = true;
        invalidateFlatCache(t);
      }
    }
  }
  if (changed) {
    emit clipsChanged(trackIndex);
  }
}

void TrackModel::setEnvelopeNode(int trackIndex, int clipIndex, int nodeIndex,
                                 double timeSec, float gain) {
  if (!isValidIndex(trackIndex))
    return;
  bool changed = false;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[trackIndex];
    if (clipIndex >= 0 && clipIndex < t.clips.size()) {
      Clip &c = t.clips[clipIndex];
      if (nodeIndex >= 0 && nodeIndex < c.envelope.size()) {
        c.envelope[nodeIndex] = QPointF(timeSec, gain);
        std::sort(
            c.envelope.begin(), c.envelope.end(),
            [](const QPointF &a, const QPointF &b) { return a.x() < b.x(); });
        changed = true;
        invalidateFlatCache(t);
      }
    }
  }
  if (changed) {
    emit clipsChanged(trackIndex);
  }
}

QVariantList TrackModel::getEnvelopeNodes(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  QVariantList list;
  if (isValidIndex(trackIndex)) {
    const Track &t = m_tracks[trackIndex];
    if (clipIndex >= 0 && clipIndex < t.clips.size()) {
      const Clip &c = t.clips[clipIndex];
      for (const QPointF &pt : c.envelope) {
        QVariantMap node;
        node["x"] = pt.x();
        node["y"] = pt.y();
        list.append(node);
      }
    }
  }
  return list;
}

double TrackModel::clipFadeInSec(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return 0.0;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return 0.0;
  const int sr = t.sources.isEmpty() ? 48000 : t.sources.first().sampleRate;
  return double(t.clips[clipIndex].fadeInLen) / sr;
}

double TrackModel::clipFadeOutSec(int trackIndex, int clipIndex) const {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return 0.0;
  const Track &t = m_tracks[trackIndex];
  if (clipIndex < 0 || clipIndex >= t.clips.size())
    return 0.0;
  const int sr = t.sources.isEmpty() ? 48000 : t.sources.first().sampleRate;
  return double(t.clips[clipIndex].fadeOutLen) / sr;
}

// ============================================================================
//  deleteRegionNoRipple — corta clips en la región SIN desplazar los demás
// ============================================================================
qint64 TrackModel::deleteRegionNoRipple(int index, double startSec,
                                        double endSec) {
  if (endSec <= startSec)
    return 0;

  if (index < 0) {
    qint64 maxRemoved = 0;
    for (int i = 0; i < m_tracks.size(); ++i) {
      if (m_tracks[i].muted)
        continue;
      maxRemoved =
          std::max(maxRemoved, deleteRegionNoRipple(i, startSec, endSec));
    }
    return maxRemoved;
  }
  if (!isValidIndex(index))
    return 0;

  qint64 removedFrames = 0;
  {
    QMutexLocker lock(&m_bufMutex);
    Track &t = m_tracks[index];
    if (t.clips.isEmpty() || t.sources.isEmpty())
      return 0;

    const int sr = t.sources.first().sampleRate;
    const qint64 startFrame = qint64(startSec * sr);
    const qint64 endFrame = qint64(endSec * sr);
    if (endFrame <= startFrame)
      return 0;
    removedFrames = endFrame - startFrame;

    QVector<Clip> out;
    out.reserve(t.clips.size() + t.clips.size()); // worst case: split en 2

    for (const auto &c : t.clips) {
      const qint64 cStart = c.timelineStart;
      const qint64 cEnd = c.timelineStart + c.length;

      if (cEnd <= startFrame || cStart >= endFrame) {
        // Sin solape: conservar tal cual (NO desplazar).
        out.append(c);
        continue;
      }

      // Hay solape: dejar la parte izquierda si existe.
      if (cStart < startFrame) {
        Clip left = c;
        left.length = startFrame - cStart;
        if (left.length > 0)
          out.append(left);
      }
      // Dejar la parte derecha si existe (SIN desplazar hacia atrás).
      if (cEnd > endFrame) {
        Clip right = c;
        const qint64 offset = endFrame - cStart; // desde inicio original
        right.timelineStart = endFrame;          // posición absoluta
        right.sourceOffset = c.sourceOffset + offset;
        right.length = cEnd - endFrame;
        shiftClipEnvelope(right,  offset,
                          (c.sourceIdx >= 0 && c.sourceIdx < t.sources.size())
                              ? t.sources[c.sourceIdx].sampleRate : sr);
        if (right.length > 0)
          out.append(right);
      }
      // La parte central del clip se descarta.
    }

    t.clips = out;
    invalidateFlatCache(t);
  }

  emit clipsChanged(index);
  emitRowChanged(index, {DurationRole, HasAudioRole});
  emit trackPeaksUpdated(index);
  return removedFrames;
}

void TrackModel::onRNNoiseFinished(int trackIndex, int sourceIdx,
                                   const QVector<float> &processedSamples) {
  QMutexLocker lock(&m_bufMutex);
  if (!isValidIndex(trackIndex))
    return;
  Track &t = m_tracks[trackIndex];
  if (sourceIdx < 0 || sourceIdx >= t.sources.size())
    return;

  AudioSource &src = t.sources[sourceIdx];
  if (processedSamples.size() != src.samplesSize())
    return; // resultado de otro buffer: descartar
  src.processedSamples = std::make_shared<QVector<float>>(processedSamples);
  // (La limpieza del worker la hace quien lo creó, por clave de identidad.)
  invalidateFlatCache(t);
  lock.unlock();
  emit trackPeaksUpdated(trackIndex); // triggers UI update
}

TrackModel::BufferIdentity TrackModel::bufferIdentity(const AudioSource &src) {
  BufferIdentity id;
  if (src.isMmapped()) {
    id.isMmap = true;
    id.mmap = src.mmapBuffer;
    id.key = reinterpret_cast<quintptr>(src.mmapBuffer.get());
  } else {
    id.samples = src.samples;
    id.key = reinterpret_cast<quintptr>(src.samples.get());
  }
  return id;
}

bool TrackModel::findSourceByIdentity(const BufferIdentity &id, int hintTrack,
                                      int hintSource, int &outTrack,
                                      int &outSource) const {
  const auto mm = id.mmap.lock();
  const auto sm = id.samples.lock();
  if (id.isMmap ? !mm : !sm)
    return false; // el buffer ya no existe
  auto matches = [&](const AudioSource &src) {
    if (id.isMmap)
      return src.mmapBuffer == mm;
    return !src.isMmapped() && src.samples == sm;
  };
  if (isValidIndex(hintTrack) && hintSource >= 0 &&
      hintSource < m_tracks[hintTrack].sources.size() &&
      matches(m_tracks[hintTrack].sources[hintSource])) {
    outTrack = hintTrack;
    outSource = hintSource;
    return true;
  }
  for (int ti = 0; ti < m_tracks.size(); ++ti) {
    const auto &srcs = m_tracks[ti].sources;
    for (int si = 0; si < srcs.size(); ++si) {
      if (matches(srcs[si])) {
        outTrack = ti;
        outSource = si;
        return true;
      }
    }
  }
  return false;
}

void TrackModel::commitRNNoiseResult(const BufferIdentity &id, int hintTrack,
                                     int hintSource,
                                     const QVector<float> &processedSamples) {
  int ti = -1, si = -1;
  {
    QMutexLocker lock(&m_bufMutex);
    if (!findSourceByIdentity(id, hintTrack, hintSource, ti, si)) {
      lock.unlock();
      // El buffer cambió mientras se procesaba: re-evaluar la pista.
      if (isValidIndex(hintTrack))
        QMetaObject::invokeMethod(this, "checkRNNoiseProcessing",
                                  Qt::QueuedConnection, Q_ARG(int, hintTrack));
      return;
    }
  }
  onRNNoiseFinished(ti, si, processedSamples);
}

void TrackModel::checkRNNoiseProcessing(int trackIndex) {
  if (!isValidIndex(trackIndex))
    return;
  QMutexLocker lock(&m_bufMutex);
  Track &t = m_tracks[trackIndex];
  if (!t.fxChain || !t.fxChain->deNoiser() ||
      !t.fxChain->deNoiser()->enabled() ||
      t.fxChain->deNoiser()->reduction() <= 0.0f) {
    // If disabled or reduction is 0, we can cancel workers or just let them
    // finish. But we invalidate flat cache so it falls back to dry immediately,
    // and we free processedSamples cache to reclaim memory.
    for (auto &src : t.sources) {
      // reset() sin clear(): el vector puede estar compartido con copias
      // (undo/portapapeles) y vaciarlo les borraría su caché.
      src.processedSamples.reset();
    }
    invalidateFlatCache(t);
    return;
  }

  // DeNoiser is active and reduction > 0. Check all sources to see if they need
  // processing.
  bool startedAny = false;
  for (int s = 0; s < t.sources.size(); ++s) {
    AudioSource &src = t.sources[s];
    if (src.samplesSize() == 0)
      continue;
    if (src.processedVec().size() == src.samplesSize())
      continue; // already processed

    const BufferIdentity ident = bufferIdentity(src);
    const quintptr workerKey = ident.key;
    if (m_noiseWorkers.contains(workerKey))
      continue; // already processing

    auto *worker = new RNNoiseWorker(this);
    m_noiseWorkers.insert(workerKey, worker);

    connect(worker, &RNNoiseWorker::processingFinished, this,
            [this, workerKey, worker, ident](int tIdx, int sIdx,
                                             const QVector<float> &outSamples) {
              // Quitar SOLO este worker (antes se borraba una clave
              // equivocada por índice de pista).
              if (m_noiseWorkers.value(workerKey) == worker)
                m_noiseWorkers.remove(workerKey);
              worker->deleteLater();
              // Aplicar al source que sigue usando el mismo buffer (las
              // pistas pueden haberse movido o el buffer reemplazado).
              commitRNNoiseResult(ident, tIdx, sIdx, outSamples);
            });

    QVector<float> inSamples;
    if (src.isMmapped()) {
      inSamples.resize(src.samplesSize());
      std::memcpy(inSamples.data(), src.samplesConstData(), src.samplesSize() * sizeof(float));
    } else {
      inSamples = src.samplesVec();
    }

    worker->processOffline(trackIndex, s, inSamples, src.sampleRate,
                           src.channels);
    startedAny = true;
  }

  if (!startedAny) {
    // All sources are processed. Just invalidate cache so it mixes.
    invalidateFlatCache(t);
  }
}

double TrackModel::detectHumFrequency(int trackIndex, double startSec, double endSec) const {
  int totalFramesInt = 0, ch = 0, sr = 0;
  const float *data = trackSamplesData(trackIndex, &totalFramesInt, &ch, &sr);
  if (!data || totalFramesInt <= 0 || ch <= 0 || sr <= 0)
    return 50.0; // default fallback

  qint64 startFrame = std::clamp<qint64>(startSec * sr, 0, totalFramesInt);
  qint64 endFrame = std::clamp<qint64>(endSec * sr, 0, totalFramesInt);
  qint64 N = std::min<qint64>(endFrame - startFrame, 2 * sr); // limit to 2 seconds
  if (N < 256) {
    return 50.0;
  }

  // Goertzel magnitude analyzer helper
  auto goertzelMag = [](const float *channelData, int step, double freq, int sampleRate, int length) -> double {
    int k = (int)(0.5 + (length * freq) / sampleRate);
    double omega = 2.0 * M_PI * k / length;
    double coeff = 2.0 * std::cos(omega);
    double s0 = 0, s1 = 0, s2 = 0;
    for (int i = 0; i < length; ++i) {
      float x = channelData[i * step];
      s0 = x + coeff * s1 - s2;
      s2 = s1;
      s1 = s0;
    }
    return s1 * s1 + s2 * s2 - coeff * s1 * s2;
  };

  // Analyze starting from startFrame
  const float *subData = data + startFrame * ch;

  // Compare 50Hz vs 60Hz energy
  double m50 = goertzelMag(subData, ch, 50.0, sr, N);
  double m60 = goertzelMag(subData, ch, 60.0, sr, N);
  double center = (m60 > m50) ? 60.0 : 50.0;

  // Search fine peak in steps of 0.1Hz around the center frequency
  double bestFreq = center;
  double bestMag = 0.0;
  for (double f = center - 2.0; f <= center + 2.0; f += 0.1) {
    double m = goertzelMag(subData, ch, f, sr, N);
    if (m > bestMag) {
      bestMag = m;
      bestFreq = f;
    }
  }

  return bestFreq;
}

int TrackModel::deClickSelection(int trackIndex, double startSec, double endSec, float thresholdDb, double sensitivity) {
  if (!isValidIndex(trackIndex))
    return 0;

  QMutexLocker lock(&m_bufMutex);
  Track &t = m_tracks[trackIndex];
  if (t.clips.isEmpty() || t.sources.isEmpty())
    return 0;

  const int sr = t.sources.first().sampleRate;
  const int ch = t.sources.first().channels;

  qint64 startFrame = std::clamp<qint64>(startSec * sr, 0, std::numeric_limits<qint64>::max());
  qint64 endFrame = std::clamp<qint64>(endSec * sr, 0, std::numeric_limits<qint64>::max());
  if (endFrame <= startFrame)
    return 0;

  int totalClicks = 0;

  // k maps sensitivity (0.0 to 1.0) to local threshold multiplier:
  // low sensitivity = high threshold (k ≈ 6.5), high sensitivity = low threshold (k ≈ 3.0)
  double k = 6.5 - (std::clamp(sensitivity, 0.0, 1.0) * 3.5);
  float absFloor = std::pow(10.0f, thresholdDb / 20.0f);

  for (auto &src : t.sources) {
    if (src.channels != ch) continue;

    qint64 srcFrames = src.samplesSize() / ch;

    for (const auto &clip : t.clips) {
      if (clip.sourceIdx < 0 || &t.sources[clip.sourceIdx] != &src) continue;

      qint64 clipTimelineStart = clip.timelineStart;
      qint64 clipTimelineEnd = clip.timelineStart + clip.length;

      // Intersect selection and clip
      qint64 intersectStart = std::max(startFrame, clipTimelineStart);
      qint64 intersectEnd = std::min(endFrame, clipTimelineEnd);
      if (intersectEnd <= intersectStart) continue;

      // Convert to source offset
      qint64 fromSourceOffset = clip.sourceOffset + (intersectStart - clip.timelineStart);
      qint64 toSourceOffset = clip.sourceOffset + (intersectEnd - clip.timelineStart);

      qint64 len = toSourceOffset - fromSourceOffset;
      if (len < 128) continue;

      int maxW = std::max(8, (int)(sr * 0.002));
      int minW = 2;
      int margin = 2;

      detachSamples(src, trackIndex);
      float *x = src.samplesData();
      if (!x) continue;

      for (int c2 = 0; c2 < ch; ++c2) {
        qint64 offset = fromSourceOffset;

        double ema = 0.0;
        int boot = std::min<int>(2048, len);
        for (int i = 1; i < boot; ++i) {
          ema += std::abs(x[(offset + i) * ch + c2] - x[(offset + i - 1) * ch + c2]);
        }
        ema = ema / (boot - 1);
        if (ema < 1e-4) ema = 1e-4;

        double alpha = 1.0 / 2048.0;
        qint64 i = 4;

        while (i < len - maxW - 4) {
          qint64 idx = offset + i;
          float sd = x[idx * ch + c2] - x[(idx - 1) * ch + c2];
          float d = std::abs(sd);

          if (d > ema * k && d > absFloor) {
            float thresh = d * 0.4f;
            qint64 end = i + 1;
            qint64 maxEnd = i + maxW;
            float posMax = sd;
            float negMax = sd;

            while (end < maxEnd && std::abs(x[(offset + end) * ch + c2] - x[(offset + end - 1) * ch + c2]) > thresh) {
              float dd = x[(offset + end) * ch + c2] - x[(offset + end - 1) * ch + c2];
              if (dd > posMax) posMax = dd;
              if (dd < negMax) negMax = dd;
              ++end;
            }

            qint64 w = end - i;
            bool hitMax = (end >= maxEnd);
            bool bipolar = (posMax > thresh && -negMax > thresh);

            if (w >= minW && !hitMax && bipolar) {
              qint64 s = i - margin;
              qint64 e = end + margin;
              if (s < 2) s = 2;
              if (e > len - 2) e = len - 2;

              float x0 = x[(offset + s - 1) * ch + c2];
              float x1 = x[(offset + e) * ch + c2];
              float m0 = 0.5f * (x[(offset + s) * ch + c2] - x[(offset + s - 2) * ch + c2]);
              float m1 = 0.5f * (x[(offset + e + 1) * ch + c2] - x[(offset + e - 1) * ch + c2]);
              float span = e - (s - 1);

              for (qint64 j = s; j < e; ++j) {
                float t_val = (j - (s - 1)) / span;
                float t2 = t_val * t_val;
                float t3 = t2 * t_val;
                float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
                float h10 = t3 - 2.0f * t2 + t_val;
                float h01 = -2.0f * t3 + 3.0f * t2;
                float h11 = t3 - t2;
                x[(offset + j) * ch + c2] = h00 * x0 + h10 * m0 * span + h01 * x1 + h11 * m1 * span;
              }

              totalClicks++;
              i = e + 4;
              continue;
            }
          }

          ema = ema * (1.0 - alpha) + d * alpha;
          if (ema < 1e-4) ema = 1e-4;
          ++i;
        }
      }

      updateSourcePeaksInRange(src, fromSourceOffset, toSourceOffset);

      if (src.mipmap) {
        loadSourceMipmap(src);
      }
      src.isDirty = true;
    }
  }

  if (totalClicks > 0) {
    invalidateFlatCache(t);
    lock.unlock();

    emit trackPeaksUpdated(trackIndex);
    emit clipsChanged(trackIndex);
  }

  return totalClicks;
}

