// SPDX-License-Identifier: GPL-2.0-or-later
#include <QtWidgets>
#include <QAudioSink>
#include <QAudioDevice>
#include <QMediaDevices>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <cmath>
#include <array>

class Receiver : public QObject {
    Q_OBJECT
    int fd = -1;
    QString video;
    QTimer *timer = nullptr;
    QTimer *seekTimer = nullptr;
    bool seeking = false, seekConfirmed = false;
    int seekStart = 98900, seekCandidate = 98900, seekDirection = 1, seekSteps = 0;
    // US FM channel grid; Si4702 AN230 recommends a 25 dBuV RSSI threshold.
    static constexpr int SeekThreshold = 25 * 873;
    void advanceSeek() {
        if (!seeking) return;
        int index = seekDirection > 0 ? (seekCandidate - 87500) / 200 + 1
                                     : (seekCandidate - 87500 + 199) / 200 - 1;
        if (index > 102) index = 0;
        if (index < 0) index = 102;
        seekCandidate = 87500 + index * 200;
        if (++seekSteps > 103 || seekCandidate == seekStart) { finishSeek(false, false); return; }
        tune(seekCandidate);
        if (!seeking || fd < 0) return;
        emit seekProgress(seekCandidate);
        seekConfirmed = false;
        seekTimer->start(100);
    }
    void checkSeek() {
        if (!seeking || fd < 0) return;
        v4l2_tuner t{};
        if (::ioctl(fd, VIDIOC_G_TUNER, &t) < 0) {
            const QString message = failure(tr("Could not read the FM signal"));
            stop(); emit error(message); return;
        }
        emit signalLevel(qRound(t.signal * 100.0 / 65535), t.rxsubchans & V4L2_TUNER_SUB_STEREO);
        if (t.signal >= SeekThreshold) {
            if (seekConfirmed) finishSeek(true, false);
            else { seekConfirmed = true; seekTimer->start(100); }
        } else advanceSeek();
    }
    void finishSeek(bool found, bool cancelled) {
        seeking = false;
        if (seekTimer) seekTimer->stop();
        if (!found) { tune(seekStart); if (fd < 0) return; }
        emit seekFinished(found ? seekCandidate : seekStart, found, cancelled);
    }
    QString failure(const QString &action) {
        return errno == EBUSY ? tr("The card is in use. Stop TV playback or recording, then try again.")
            : action + ": " + QString::fromLocal8Bit(strerror(errno));
    }
public slots:
    void tune(int khz) {
        if (fd < 0) {
            for (const QString &name : QDir("/sys/class/video4linux").entryList({"radio*"}, QDir::Dirs)) {
                QFile n("/sys/class/video4linux/" + name + "/name");
                if (!n.open(QIODevice::ReadOnly) || !n.readAll().startsWith("HVR2255 FM radio")) continue;
                fd = ::open(qPrintable("/dev/" + name), O_RDWR | O_CLOEXEC);
                if (fd < 0) { emit error(failure(tr("Cannot open radio"))); return; }
                const QString device = QFileInfo("/sys/class/video4linux/" + name + "/device").canonicalFilePath();
                for (const QString &v : QDir("/sys/class/video4linux").entryList({"video*"}, QDir::Dirs, QDir::Name)) {
                    const QString base = "/sys/class/video4linux/" + v;
                    QFile index(base + "/index");
                    if (QFileInfo(base + "/device").canonicalFilePath() == device &&
                        index.open(QIODevice::ReadOnly) && index.readAll().trimmed() == "0") {
                        video = "/dev/" + v; break;
                    }
                }
                break;
            }
            if (fd < 0) { emit error(tr("FM receiver not found. Install radio-support for the running kernel.")); return; }
            if (video.isEmpty()) { stop(); emit error(tr("The radio audio capture device was not found.")); return; }
        }
        v4l2_frequency f{}; f.type = V4L2_TUNER_RADIO; f.frequency = khz * 16;
        if (::ioctl(fd, VIDIOC_S_FREQUENCY, &f) < 0) { const auto message = failure(tr("Could not tune")); stop(); emit error(message); return; }
        emit tuned(khz, video);
        if (!timer) {
            timer = new QTimer(this);
            connect(timer, &QTimer::timeout, this, [this] {
                if (fd < 0) return;
                v4l2_tuner t{};
                if (::ioctl(fd, VIDIOC_G_TUNER, &t) == 0)
                    emit signalLevel(qRound(t.signal * 100.0 / 65535), t.rxsubchans & V4L2_TUNER_SUB_STEREO);
            });
        }
        timer->start(1000);
    }
    void seek(bool upward, int start) {
        if (seeking) return;
        if (fd < 0) { tune(start); if (fd < 0) return; }
        if (!seekTimer) {
            seekTimer = new QTimer(this); seekTimer->setSingleShot(true);
            connect(seekTimer, &QTimer::timeout, this, &Receiver::checkSeek);
        }
        seeking = true; seekStart = start; seekCandidate = start;
        seekDirection = upward ? 1 : -1; seekSteps = 0;
        advanceSeek();
    }
    void cancelSeek() { if (seeking) finishSeek(false, true); }
    void stop() {
        seeking = false;
        if (seekTimer) seekTimer->stop();
        if (timer) timer->stop();
        if (fd >= 0) { ::close(fd); fd = -1; }
        video.clear();
        emit stopped();
    }
signals:
    void tuned(int khz, const QString &video);
    void seekProgress(int khz);
    void seekFinished(int khz, bool found, bool cancelled);
    void signalLevel(int percent, bool stereo);
    void error(const QString &message);
    void stopped();
};

class Sound : public QObject {
    Q_OBJECT
    QProcess decoder;
    QAudioSink *sink = nullptr;
    QIODevice *output = nullptr;
    QTimer pump, watchdog;
    QByteArray pending, errors;
    bool stopping = false, received = false;
    float volume = .25f;
public:
    explicit Sound(QObject *parent = nullptr) : QObject(parent) {
        pump.setInterval(10);
        watchdog.setSingleShot(true);
        connect(&watchdog, &QTimer::timeout, this, [this] { emit error(tr("No audio arrived from the tuner. Stop playback and try again.")); });
        connect(&decoder, &QProcess::readyReadStandardOutput, this, [this] {
            pending += decoder.readAllStandardOutput();
            if (pending.size() > 192000) pending.remove(0, (pending.size() - 96000) / 4 * 4);
            if (!received && !pending.isEmpty()) { received = true; emit playing(); }
            watchdog.start(15000);
        });
        connect(&decoder, &QProcess::readyReadStandardError, this, [this] { errors = (errors + decoder.readAllStandardError()).right(4000); });
        connect(&decoder, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (!stopping && e == QProcess::FailedToStart) emit error(tr("FFmpeg could not start. Check that ffmpeg is installed."));
        });
        connect(&decoder, qOverload<int,QProcess::ExitStatus>(&QProcess::finished), this, [this](int, QProcess::ExitStatus) {
            if (!stopping) emit error(tr("Radio audio stopped unexpectedly.") + "\n" + QString::fromLocal8Bit(errors).trimmed());
        });
        connect(&pump, &QTimer::timeout, this, [this] {
            if (!sink || !output || pending.isEmpty()) return;
            const qsizetype count = qMin<qsizetype>(sink->bytesFree(), pending.size()) / 4 * 4;
            if (!count) return;
            const qint64 written = output->write(pending.constData(), count);
            if (written <= 0) return;
            double l = 0, r = 0;
            const auto *samples = reinterpret_cast<const qint16 *>(pending.constData());
            const int frames = written / 4;
            for (int i = 0; i < frames; ++i) { l += double(samples[2*i])*samples[2*i]; r += double(samples[2*i+1])*samples[2*i+1]; }
            auto level = [frames](double power) { return frames ? qBound(0.0, (20*std::log10(std::sqrt(power/frames)/32768.0 + 1e-9) + 60)/60, 1.0) : 0.0; };
            emit levels(level(l), level(r));
            pending.remove(0, written);
        });
    }
    ~Sound() override { stop(); }
    void setVolume(float value) { volume = value; if (sink) sink->setVolume(value); }
    void start(const QString &device) {
        stop(); stopping = false; received = false; errors.clear();
        const QAudioDevice audio = QMediaDevices::defaultAudioOutput();
        QAudioFormat format; format.setSampleRate(48000); format.setChannelCount(2); format.setSampleFormat(QAudioFormat::Int16);
        if (audio.isNull() || !audio.isFormatSupported(format)) { emit error(tr("No audio output supports 48 kHz stereo playback.")); return; }
        sink = new QAudioSink(audio, format, this); sink->setVolume(volume); sink->setBufferSize(48000);
        output = sink->start();
        if (!output) { emit error(tr("Could not open the selected audio output.")); return; }
        connect(sink, &QAudioSink::stateChanged, this, [this](QtAudio::State state) {
            if (!stopping && sink && state == QtAudio::StoppedState && sink->error() != QtAudio::NoError)
                emit error(tr("The audio output disconnected. Select an output in KDE and try again."));
        });
        decoder.start("ffmpeg", {"-nostdin", "-loglevel", "warning", "-probesize", "32768", "-analyzeduration", "500000", "-f", "mpeg", "-i", device,
                                "-map", "0:a:0", "-vn", "-ac", "2", "-ar", "48000", "-f", "s16le", "pipe:1"});
        pump.start(); watchdog.start(15000);
    }
    void stop() {
        stopping = true; pump.stop(); watchdog.stop();
        if (decoder.state() != QProcess::NotRunning) {
            decoder.terminate(); if (!decoder.waitForFinished(700)) { decoder.kill(); decoder.waitForFinished(2000); }
        }
        if (sink) { sink->stop(); delete sink; sink = nullptr; }
        output = nullptr; pending.clear(); emit levels(0,0);
    }
signals:
    void levels(double left, double right);
    void playing();
    void error(const QString &message);
};

class RadioDisplay : public QWidget {
    Q_OBJECT
public:
    int frequency = 98900, signal = 0;
    QString station = "98.9 The Bear", state = "READY";
    double left = 0, right = 0;
    bool stereo = false;
    explicit RadioDisplay(QWidget *parent = nullptr) : QWidget(parent) { setMinimumSize(540, 230); setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed); }
    QSize sizeHint() const override { return QSize(640,230); }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        const QRect panel = rect().adjusted(1,1,-1,-1);
        p.setPen(QPen(QColor("#435847"),2)); p.setBrush(QColor("#111d18")); p.drawRoundedRect(panel,12,12);
        const QColor bright("#c7f5a1"), dim("#88a882");
        QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont); mono.setBold(true); mono.setPointSize(11); p.setFont(mono); p.setPen(dim);
        p.drawText(QRect(24,18,width()-48,25),Qt::AlignLeft,state);
        p.drawText(QRect(24,18,width()-48,25),Qt::AlignRight,QString("FM  •  %1").arg(stereo ? "STEREO" : "MONO"));
        mono.setPointSize(46); p.setFont(mono); p.setPen(bright);
        p.drawText(QRect(22,46,width()-45,78),Qt::AlignLeft,QString::number(frequency/1000.0,'f',frequency%100?2:1));
        mono.setPointSize(14); p.setFont(mono); p.drawText(QRect(width()-110,79,80,30),Qt::AlignRight,"MHz");
        mono.setPointSize(13); p.setFont(mono); p.drawText(QRect(26,126,width()-50,26),Qt::AlignLeft,QFontMetrics(mono).elidedText(station,Qt::ElideRight,width()-52));
        mono.setPointSize(9); p.setFont(mono); p.setPen(dim);
        p.drawText(QRect(26,164,16,18),"L"); p.drawText(QRect(26,189,16,18),"R");
        const int bars = 30, step = (width()-180)/bars;
        for (int row=0; row<2; ++row) for(int i=0; i<bars; ++i) {
            const bool lit = i < qRound((row ? right : left)*bars);
            p.fillRect(48+i*step,166+row*25,step-3,13,lit ? QColor(i>25 ? "#f1bd62" : "#a8e884") : QColor("#263c2c"));
        }
        p.setPen(dim); p.drawText(QRect(width()-119,165,92,43),Qt::AlignRight|Qt::AlignVCenter,QString("SIGNAL\n%1%").arg(signal));
    }
};

class Window : public QWidget {
    Q_OBJECT
    struct Favorite { int frequency = 0; QString name; };
    std::array<Favorite,6> favorites;
    std::array<QPushButton *,6> buttons;
    QSettings settings;
    RadioDisplay *display;
    QDoubleSpinBox *frequency;
    QPushButton *play, *seekPrevious, *seekNext, *cancelSeek;
    QLabel *status;
    QSlider *volume;
    QToolButton *mute;
    Receiver *receiver;
    QThread thread;
    Sound sound;
    bool active = false, capturing = false, closing = false, seeking = false;
    int current = 98900;
public:
    explicit Window() : sound(this) {
        setWindowTitle(tr("FM Radio")); setWindowIcon(QIcon::fromTheme("radio")); resize(690,530);
        auto *layout = new QVBoxLayout(this); layout->setContentsMargins(22,18,22,18); layout->setSpacing(15);
        auto *title = new QLabel(tr("FM Radio")); auto font = title->font(); font.setPointSize(19); font.setBold(true); title->setFont(font); layout->addWidget(title);
        display = new RadioDisplay; display->setObjectName("lcd"); layout->addWidget(display);
        current = qBound(87500, settings.value("frequency",98900).toInt()/50*50,108000);
        auto *controls = new QHBoxLayout;
        play = new QPushButton(QIcon::fromTheme("media-playback-start"),tr("Listen")); play->setObjectName("listen"); play->setMinimumHeight(38); controls->addWidget(play);
        auto *down = new QToolButton; down->setObjectName("stepDown"); down->setText("−"); down->setToolTip(tr("Tune down 0.1 MHz")); controls->addWidget(down);
        frequency = new QDoubleSpinBox; frequency->setObjectName("frequency"); frequency->setRange(87.5,108); frequency->setDecimals(2); frequency->setSingleStep(.1); frequency->setSuffix(" MHz"); frequency->setKeyboardTracking(false); frequency->setValue(current/1000.0); controls->addWidget(frequency);
        auto *up = new QToolButton; up->setObjectName("stepUp"); up->setText("+"); up->setToolTip(tr("Tune up 0.1 MHz")); controls->addWidget(up); controls->addSpacing(16);
        mute = new QToolButton; mute->setText(tr("Mute")); mute->setToolButtonStyle(Qt::ToolButtonTextBesideIcon); mute->setIcon(QIcon::fromTheme("audio-volume-high")); mute->setToolTip(tr("Mute")); mute->setCheckable(true); controls->addWidget(mute);
        volume = new QSlider(Qt::Horizontal); volume->setObjectName("volume"); volume->setRange(0,100); volume->setValue(qBound(0,settings.value("volume",25).toInt(),100)); volume->setToolTip(tr("Volume")); controls->addWidget(volume,1); layout->addLayout(controls);
        auto *seekRow = new QHBoxLayout;
        seekPrevious = new QPushButton(tr("Seek Previous")); seekPrevious->setObjectName("seekPrevious");
        seekNext = new QPushButton(tr("Seek Next")); seekNext->setObjectName("seekNext");
        cancelSeek = new QPushButton(tr("Cancel Seek")); cancelSeek->setObjectName("cancelSeek"); cancelSeek->setEnabled(false);
        seekPrevious->setToolTip(tr("Find the previous strong FM signal; wraps around the band."));
        seekNext->setToolTip(tr("Find the next strong FM signal; wraps around the band."));
        seekRow->addWidget(seekPrevious); seekRow->addWidget(seekNext); seekRow->addWidget(cancelSeek); layout->addLayout(seekRow);
        auto *heading = new QLabel(tr("FAVORITES")); layout->addWidget(heading);
        auto *grid = new QGridLayout; grid->setSpacing(8);
        for (int i=0;i<6;++i) {
            const QString group = QString("favorites/%1/").arg(i);
            favorites[i].frequency = settings.value(group+"frequency",i==0 ? 98900 : 0).toInt();
            favorites[i].name = settings.value(group+"name",i==0 ? "98.9 The Bear" : "").toString();
            if (favorites[i].frequency < 87500 || favorites[i].frequency >108000 || favorites[i].frequency%50) favorites[i] = {};
            buttons[i] = new QPushButton; buttons[i]->setObjectName(QString("favorite%1").arg(i+1)); buttons[i]->setMinimumHeight(qMax(48, buttons[i]->fontMetrics().height()*2+18)); buttons[i]->setContextMenuPolicy(Qt::CustomContextMenu); grid->addWidget(buttons[i],i/3,i%3);
            connect(buttons[i], &QPushButton::clicked, this, [this,i] { if (favorites[i].frequency) frequency->setValue(favorites[i].frequency/1000.0); else saveFavorite(i); });
            connect(buttons[i], &QPushButton::customContextMenuRequested, this, [this,i](const QPoint &pos) {
                QMenu menu;
                menu.addAction(tr("Save current station here…"),this,[this,i] {saveFavorite(i);});
                auto *rename = menu.addAction(tr("Rename…"),this,[this,i] { editFavorite(i,favorites[i].frequency); }); rename->setEnabled(favorites[i].frequency);
                auto *clear = menu.addAction(tr("Clear"),this,[this,i] { storeFavorite(i,0,{}); }); clear->setEnabled(favorites[i].frequency);
                menu.exec(buttons[i]->mapToGlobal(pos));
            });
        }
        layout->addLayout(grid);
        auto *hint = new QLabel(tr("Right-click a favorite to save, rename, or clear it.")); hint->setForegroundRole(QPalette::PlaceholderText); layout->addWidget(hint);
        status = new QLabel(tr("Ready. Stop TV before listening; stop radio before watching TV.")); status->setObjectName("status"); status->setWordWrap(true); status->setMinimumHeight(38); layout->addWidget(status);
        receiver = new Receiver; receiver->moveToThread(&thread); connect(&thread,&QThread::finished,receiver,&QObject::deleteLater); thread.start();
        connect(this,&Window::tuneRequest,receiver,&Receiver::tune);
        connect(this,&Window::stopRequest,receiver,&Receiver::stop);
        connect(this,&Window::seekRequest,receiver,&Receiver::seek);
        connect(this,&Window::cancelSeekRequest,receiver,&Receiver::cancelSeek);
        connect(seekPrevious,&QPushButton::clicked,this,[this]{ startSeek(false); });
        connect(seekNext,&QPushButton::clicked,this,[this]{ startSeek(true); });
        connect(cancelSeek,&QPushButton::clicked,this,[this]{ cancelSeek->setEnabled(false); emit cancelSeekRequest(); });
        connect(receiver,&Receiver::seekProgress,this,[this](int khz) {
            if (!active || !seeking) return;
            display->frequency=khz; display->state="SEEKING"; display->station=tr("Searching for a station…"); display->update();
        });
        connect(receiver,&Receiver::seekFinished,this,[this](int khz,bool found,bool cancelled) {
            if (!active) return;
            setSeeking(false); current=khz;
            { QSignalBlocker blocker(frequency); frequency->setValue(khz/1000.0); }
            settings.setValue("frequency",current); refresh();
            display->state=capturing?"ON AIR":"TUNING"; display->update();
            status->setText(cancelled ? tr("Seek cancelled. Returned to %1 MHz.").arg(khz/1000.0,0,'f',1)
                : found ? tr("Found an FM signal at %1 MHz.").arg(khz/1000.0,0,'f',1)
                : tr("No clear station found. Kept %1 MHz. Check the FM antenna.").arg(khz/1000.0,0,'f',1));
        });
        connect(receiver,&Receiver::tuned,this,[this](int khz,const QString &video) {
            if (!active) return;
            display->frequency=khz; display->update();
            if (!capturing) { capturing=true; sound.start(video); }
        });
        connect(receiver,&Receiver::signalLevel,this,[this](int value,bool stereo) {display->signal=value;display->stereo=stereo;display->update();});
        connect(receiver,&Receiver::error,this,&Window::fail);
        connect(receiver,&Receiver::stopped,this,[this] { if(!active) {play->setEnabled(true); display->state="READY"; display->signal=0; display->stereo=false; display->update();} });
        connect(&sound,&Sound::error,this,&Window::fail);
        connect(&sound,&Sound::playing,this,[this] { if(seeking) return; display->state="ON AIR";display->update();status->setText(tr("Listening. Stop radio to release the card for TV.")); });
        connect(&sound,&Sound::levels,this,[this](double l,double r) {display->left=l;display->right=r;display->update();});
        connect(play,&QPushButton::clicked,this,[this] { if(active) stop(); else { active=true;play->setText(tr("Stop"));play->setIcon(QIcon::fromTheme("media-playback-stop"));display->state="TUNING";display->update();status->setText(tr("Tuning the receiver…"));emit tuneRequest(current); } });
        connect(frequency,qOverload<double>(&QDoubleSpinBox::valueChanged),this,[this](double v) {
            current=qRound(v*1000/50)*50; { QSignalBlocker blocker(frequency); frequency->setValue(current/1000.0); } settings.setValue("frequency",current); refresh(); if(active) emit tuneRequest(current);
        });
        connect(down,&QToolButton::clicked,frequency,&QDoubleSpinBox::stepDown);
        connect(up,&QToolButton::clicked,frequency,&QDoubleSpinBox::stepUp);
        auto updateVolume = [this] { sound.setVolume(seeking || mute->isChecked()?0:volume->value()/100.0f); settings.setValue("volume",volume->value()); mute->setIcon(QIcon::fromTheme(mute->isChecked()?"audio-volume-muted":"audio-volume-high")); };
        connect(volume,&QSlider::valueChanged,this,updateVolume); connect(mute,&QToolButton::toggled,this,updateVolume); updateVolume(); refresh();
        resize(qMax(690, sizeHint().width()), sizeHint().height());
    }
    ~Window() override {
        closing=true; sound.stop(); QMetaObject::invokeMethod(receiver,"stop",Qt::BlockingQueuedConnection); thread.quit();thread.wait(); settings.sync();
    }
    void storeFavorite(int slot,int khz,const QString &name) {
        favorites.at(slot)={khz,name}; const QString group=QString("favorites/%1/").arg(slot);
        settings.setValue(group+"frequency",khz);settings.setValue(group+"name",name);settings.sync();refresh();
    }
    void refresh() {
        display->frequency=current; display->station=tr("FM broadcast");
        for(int i=0;i<6;++i) {
            auto &f=favorites[i];
            buttons[i]->setText(f.frequency ? QString("%1  ·  %2\n%3 MHz").arg(i+1).arg(f.name).arg(f.frequency/1000.0,0,'f',f.frequency%100?2:1) : tr("%1  ·  Save station").arg(i+1));
            buttons[i]->setToolTip(f.name); if(f.frequency==current) display->station=f.name;
        }
        display->update();
    }
    void editFavorite(int slot,int khz) {
        bool ok=false;
        const QString name=QInputDialog::getText(this,tr("Save favorite"),tr("Station name:"),QLineEdit::Normal,favorites[slot].name.isEmpty()?QString::number(khz/1000.0,'f',1)+" FM":favorites[slot].name,&ok).trimmed();
        if(ok&&!name.isEmpty()) storeFavorite(slot,khz,name.left(48));
    }
    void saveFavorite(int slot) { editFavorite(slot,current); }
    void setSeeking(bool value) {
        seeking=value;
        seekPrevious->setEnabled(!value); seekNext->setEnabled(!value); cancelSeek->setEnabled(value);
        frequency->setEnabled(!value);
        findChild<QToolButton *>("stepDown")->setEnabled(!value);
        findChild<QToolButton *>("stepUp")->setEnabled(!value);
        for (auto *button:buttons) button->setEnabled(!value);
        sound.setVolume(value || mute->isChecked()?0:volume->value()/100.0f);
    }
    void startSeek(bool upward) {
        if (seeking || !play->isEnabled()) return;
        active=true; setSeeking(true);
        play->setText(tr("Stop")); play->setIcon(QIcon::fromTheme("media-playback-stop"));
        display->state="SEEKING"; display->station=tr("Searching for a station…"); display->update();
        status->setText(tr("Searching the FM band. Audio is muted until the search ends."));
        emit seekRequest(upward,current);
    }
    void stop() {
        active=false;capturing=false;setSeeking(false);refresh();play->setEnabled(false);sound.stop(); emit stopRequest();
        play->setText(tr("Listen"));play->setIcon(QIcon::fromTheme("media-playback-start"));display->state="STOPPING";display->update();status->setText(tr("Radio stopped. The card is available for TV."));
    }
    void fail(const QString &message) { if(closing)return;stop();status->setText(message); }
signals:
    void tuneRequest(int khz);
    void stopRequest();
    void seekRequest(bool upward, int khz);
    void cancelSeekRequest();
};

#ifndef RADIO_TEST
int main(int argc,char **argv) {
    QApplication app(argc,argv); app.setOrganizationName("Voncloft"); app.setApplicationName("FM Radio"); app.setApplicationVersion("1.1.0");
    QLockFile lock(QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation)+"/voncloft-radio.lock");
    if(!lock.tryLock(0)) { QMessageBox::information(nullptr,"FM Radio","FM Radio is already open.");return 0; }
    Window window; window.show();
    const auto args=app.arguments(); const int shot=args.indexOf("--screenshot");
    if(shot>=0&&shot+1<args.size()) QTimer::singleShot(500,&window,[&]{window.grab().save(args[shot+1]);app.quit();});
    return app.exec();
}
#endif

#ifdef RADIO_TEST
#include <QtTest>
class RadioTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {
        QCoreApplication::setOrganizationName("Voncloft-tests");
        QCoreApplication::setApplicationName("Radio-tests");
        QSettings().clear();
    }
    void sixFavoritesPersistAndTune() {
        {
            Window w;
            int count=0;
            for(auto *button:w.findChildren<QPushButton *>()) if(button->objectName().startsWith("favorite")) ++count;
            QCOMPARE(count,6);
            w.storeFavorite(5,100100,"Test station");
            w.findChild<QPushButton *>("favorite6")->click();
            QCOMPARE(w.findChild<RadioDisplay *>("lcd")->frequency,100100);
            QCOMPARE(w.findChild<RadioDisplay *>("lcd")->station,QString("Test station"));
            w.findChild<QDoubleSpinBox *>("frequency")->setValue(99.13);
            QCOMPARE(w.findChild<QDoubleSpinBox *>("frequency")->value(),99.15);
        }
        {
            Window w;
            QVERIFY(w.findChild<QPushButton *>("favorite6")->text().contains("Test station"));
            w.findChild<QPushButton *>("favorite6")->click();
            QCOMPARE(w.findChild<RadioDisplay *>("lcd")->frequency,100100);
            w.storeFavorite(5,0,{});
        }
        Window w;
        QVERIFY(w.findChild<QPushButton *>("favorite6")->text().contains("Save station"));
    }
    void actualAudioAndCloseReleaseCard() {
        if(!qEnvironmentVariableIsSet("RADIO_HARDWARE_TEST")) QSKIP("Hardware test is opt-in");
        QSettings().setValue("volume",0); // Capture and meters are real; do not play noise aloud.
        {
            Window w; w.show();
            auto *button=w.findChild<QPushButton *>("listen");
            auto *lcd=w.findChild<RadioDisplay *>("lcd");
            auto *sound=w.findChild<Sound *>();
            QSignalSpy meter(sound,&Sound::levels);
            w.findChild<QPushButton *>("favorite1")->click();
            button->click();
            QTRY_COMPARE_WITH_TIMEOUT(lcd->state,QString("ON AIR"),20000);
            QTRY_VERIFY_WITH_TIMEOUT(meter.size()>10,5000);
            bool nonzero=false;
            for(const auto &reading:meter) if(reading[0].toDouble()>0 || reading[1].toDouble()>0) nonzero=true;
            QVERIFY(nonzero);
            if(qEnvironmentVariableIsSet("RADIO_TEST_SCREENSHOT")) QVERIFY(w.grab().save(qEnvironmentVariable("RADIO_TEST_SCREENSHOT")));
            w.findChild<QPushButton *>("seekPrevious")->click();
            QTRY_COMPARE_WITH_TIMEOUT(lcd->state,QString("SEEKING"),2000);
            QTest::qWait(250);
            w.findChild<QPushButton *>("cancelSeek")->click();
            QTRY_VERIFY_WITH_TIMEOUT(w.findChild<QPushButton *>("seekNext")->isEnabled(),5000);
            QCOMPARE(lcd->frequency,98900);
            w.findChild<QPushButton *>("seekNext")->click();
            QTRY_VERIFY_WITH_TIMEOUT(w.findChild<QPushButton *>("seekNext")->isEnabled(),60000);
            QVERIFY(w.findChild<QLabel *>("status")->text().contains("Found") || w.findChild<QLabel *>("status")->text().contains("No clear station"));
            QCOMPARE(lcd->frequency,qRound(w.findChild<QDoubleSpinBox *>("frequency")->value()*1000));
            w.findChild<QDoubleSpinBox *>("frequency")->setValue(100.1);
            QTRY_COMPARE_WITH_TIMEOUT(lcd->frequency,100100,5000);
            button->click();
            QTRY_COMPARE_WITH_TIMEOUT(lcd->state,QString("READY"),5000);
            int fd=::open("/dev/radio0",O_RDWR|O_CLOEXEC);QVERIFY(fd>=0);::close(fd);
            button->click();
            QTRY_COMPARE_WITH_TIMEOUT(lcd->state,QString("ON AIR"),20000);
            // Destroy an actively playing window, exercising process and device cleanup.
        }
        int fd=::open("/dev/radio0",O_RDWR|O_CLOEXEC);QVERIFY(fd>=0);::close(fd);
    }
};
QTEST_MAIN(RadioTests)
#endif
#include "main.moc"
