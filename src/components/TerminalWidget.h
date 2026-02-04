#pragma once
#include <QWidget>
#include <QProcess>

#include <vector>
#include <memory>

class QPlainTextEdit;
class QProcess;
class QTimer;
struct ConPTYState;

class TerminalWidget : public QWidget
{
    Q_OBJECT
public:
    explicit TerminalWidget(QWidget *parent = nullptr);
    ~TerminalWidget();
    void setFocusToInput();

private slots:
    void onProcessReadyRead();
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void onInterrupt();
    void flushPendingOutput();
    void pollConPTY();

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void startShell();
    bool startShellConPTY();
    void cleanupConPTY();
    void writeToProcess(const QByteArray &data);
    void sendCtrlCToProcess();
    void appendOutputText(const QString &text);
    void trimOutputIfNeeded();
    QString currentInputText() const;
    void replaceCurrentInput(const QString &text);
    int docEndPos() const;
    void hardKillProcessTree();
    QString filterExpectedEcho(const QString &text);
    QString stripAnsi(const QString &text);
    void resizeConPTY();
    void trimTrailingWhitespace(bool aggressive);
    bool isPromptLine(const QString &line) const;

    QPlainTextEdit *m_output;
    QProcess *m_proc;
    QTimer *m_flushTimer;
    QTimer *m_pollTimer;
    QByteArray m_pendingOutput;
    ConPTYState *m_conpty = nullptr;
    int m_inputStartPos = 0;
    bool m_restartShellOnExit = false;
    qint64 m_lastInterruptMs = 0;
    QString m_expectedEcho;
    QString m_echoBuffer;
    int m_ansiState = 0;
    QString m_csiParam;
    bool m_clearScreenPending = false;
    bool m_lastWasCR = false;
    bool m_atPrompt = false;
    QString m_lastPromptLine;
    bool m_ignoreNextClear = false;
    const int m_flushIntervalMs = 16;

    std::vector<QString> m_history;
    int m_historyIndex = -1;

    // limit output (avoid memory explosion)
    const int m_maxOutputChars = 200000; // adjust as needed
};
