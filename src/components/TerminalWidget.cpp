#include "TerminalWidget.h"

#include <QPlainTextEdit>
#include <QVBoxLayout>
#include <QKeyEvent>
#include <QScrollBar>
#include <QResizeEvent>
#include <QTextBlock>
#include <QMouseEvent>
#include <QDateTime>
#include <QTimer>

#ifdef Q_OS_UNIX
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#endif

#ifdef Q_OS_WIN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincon.h>
#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif
#endif

#ifdef Q_OS_WIN
struct ConPTYState
{
    HPCON hPC = nullptr;
    HANDLE hPtyInRead = nullptr;
    HANDLE hPtyOutWrite = nullptr;
    HANDLE hPipeInWrite = nullptr;
    HANDLE hPipeOutRead = nullptr;
    PROCESS_INFORMATION pi = {};
    PPROC_THREAD_ATTRIBUTE_LIST attrList = nullptr;
};

using CreatePseudoConsole_t = HRESULT (WINAPI *)(COORD, HANDLE, HANDLE, DWORD, HPCON *);
using ClosePseudoConsole_t = void (WINAPI *)(HPCON);
using ResizePseudoConsole_t = HRESULT (WINAPI *)(HPCON, COORD);
static CreatePseudoConsole_t s_createPseudoConsole = nullptr;
static ClosePseudoConsole_t s_closePseudoConsole = nullptr;
static ResizePseudoConsole_t s_resizePseudoConsole = nullptr;

static bool resolveConPTY()
{
    if (s_createPseudoConsole && s_closePseudoConsole) {
        return true;
    }
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (!kernel) {
        return false;
    }
    s_createPseudoConsole = reinterpret_cast<CreatePseudoConsole_t>(
        GetProcAddress(kernel, "CreatePseudoConsole"));
    s_closePseudoConsole = reinterpret_cast<ClosePseudoConsole_t>(
        GetProcAddress(kernel, "ClosePseudoConsole"));
    s_resizePseudoConsole = reinterpret_cast<ResizePseudoConsole_t>(
        GetProcAddress(kernel, "ResizePseudoConsole"));
    return s_createPseudoConsole && s_closePseudoConsole;
}
#endif

TerminalWidget::TerminalWidget(QWidget *parent)
    : QWidget(parent), m_proc(nullptr)
{
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(2);

    m_output = new QPlainTextEdit(this);
    // Allow editing of the current input line; we prevent edits above it in the event filter.
    m_output->setReadOnly(false);
    m_output->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_output->setPlaceholderText("Type commands here. Enter to run. Ctrl+C to interrupt.");
    m_output->setFocusPolicy(Qt::StrongFocus);
    m_output->setTextInteractionFlags(Qt::TextEditorInteraction);
    m_output->setCursorWidth(2);
    m_output->setUndoRedoEnabled(false);

    v->addWidget(m_output, 1);

    // intercept keys on the output for direct typing
    m_output->installEventFilter(this);

    m_flushTimer = new QTimer(this);
    m_flushTimer->setSingleShot(true);
    connect(m_flushTimer, &QTimer::timeout, this, &TerminalWidget::flushPendingOutput);

    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(m_flushIntervalMs);
    connect(m_pollTimer, &QTimer::timeout, this, &TerminalWidget::pollConPTY);

    startShell();
}

TerminalWidget::~TerminalWidget()
{
    cleanupConPTY();
    if (m_proc)
    {
        m_proc->kill();
        m_proc->waitForFinished(1000);
        delete m_proc;
    }
}

void TerminalWidget::startShell()
{
    if (m_flushTimer && m_flushTimer->isActive()) {
        m_flushTimer->stop();
    }
    m_pendingOutput.clear();
    m_expectedEcho.clear();
    m_echoBuffer.clear();
    m_ansiState = 0;
    m_csiParam.clear();
    m_clearScreenPending = false;
    m_lastWasCR = false;
    m_atPrompt = false;
    m_ignoreNextClear = false;

    cleanupConPTY();

    if (m_proc)
    {
        m_proc->kill();
        m_proc->waitForFinished(200);
        delete m_proc;
        m_proc = nullptr;
    }

#ifdef Q_OS_WIN
    if (startShellConPTY()) {
        return;
    }
#endif

    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::MergedChannels);

#ifdef Q_OS_WIN
    // fallback: use QProcess if ConPTY isn't available
    m_proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args){
        args->flags |= CREATE_NEW_PROCESS_GROUP; // so GenerateConsoleCtrlEvent can target it
    });
    m_proc->start("powershell.exe", QStringList()
                  << "-NoLogo"
                  << "-NoProfile"
                  << "-NoExit"
                  << "-Command"
                  << "[Console]::InputEncoding=[Console]::OutputEncoding=[System.Text.Encoding]::UTF8; Remove-Module PSReadLine -ErrorAction SilentlyContinue");
#else
    // Use user's shell
    QString shell = qEnvironmentVariable("SHELL", "/bin/bash");
    // For Unix, prefer an interactive shell:
    m_proc->start(shell, QStringList() << "-i");
#endif

    connect(m_proc, &QProcess::readyReadStandardOutput, this, &TerminalWidget::onProcessReadyRead);
    connect(m_proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, &TerminalWidget::onProcessFinished);

    if (!m_proc->waitForStarted(1000))
    {
        appendOutputText("Failed to start shell process.\n");
    }
    else
    {
        appendOutputText(QString("Shell started (pid=%1)\n").arg(m_proc->processId()));
    }
}

bool TerminalWidget::startShellConPTY()
{
#ifdef Q_OS_WIN
    if (m_conpty) {
        cleanupConPTY();
    }

    m_conpty = new ConPTYState();

    if (!resolveConPTY()) {
        appendOutputText("ConPTY: not available on this Windows version.\n");
        cleanupConPTY();
        return false;
    }

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    if (!CreatePipe(&m_conpty->hPtyInRead, &m_conpty->hPipeInWrite, &sa, 0)) {
        appendOutputText("ConPTY: failed to create input pipe.\n");
        cleanupConPTY();
        return false;
    }
    if (!CreatePipe(&m_conpty->hPipeOutRead, &m_conpty->hPtyOutWrite, &sa, 0)) {
        appendOutputText("ConPTY: failed to create output pipe.\n");
        cleanupConPTY();
        return false;
    }

    // Prevent the app-side pipe ends from being inherited.
    SetHandleInformation(m_conpty->hPipeInWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(m_conpty->hPipeOutRead, HANDLE_FLAG_INHERIT, 0);

    COORD size = {120, 30};
    if (m_output) {
        QFontMetrics fm(m_output->font());
        int cols = qMax(20, m_output->viewport()->width() / qMax(1, fm.horizontalAdvance('W')));
        int rows = qMax(5, m_output->viewport()->height() / qMax(1, fm.height()));
        size.X = static_cast<SHORT>(cols);
        size.Y = static_cast<SHORT>(rows);
    }
    HRESULT hr = s_createPseudoConsole(size, m_conpty->hPtyInRead, m_conpty->hPtyOutWrite, 0, &m_conpty->hPC);
    if (FAILED(hr)) {
        appendOutputText("ConPTY: CreatePseudoConsole failed.\n");
        cleanupConPTY();
        return false;
    }

    SIZE_T attrListSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrListSize);
    m_conpty->attrList = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(
        HeapAlloc(GetProcessHeap(), 0, attrListSize));
    if (!m_conpty->attrList) {
        appendOutputText("ConPTY: attribute list allocation failed.\n");
        cleanupConPTY();
        return false;
    }
    if (!InitializeProcThreadAttributeList(m_conpty->attrList, 1, 0, &attrListSize)) {
        appendOutputText("ConPTY: InitializeProcThreadAttributeList failed.\n");
        cleanupConPTY();
        return false;
    }
    if (!UpdateProcThreadAttribute(
            m_conpty->attrList,
            0,
            PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
            m_conpty->hPC,
            sizeof(HPCON),
            nullptr,
            nullptr)) {
        appendOutputText("ConPTY: UpdateProcThreadAttribute failed.\n");
        cleanupConPTY();
        return false;
    }

    STARTUPINFOEXW siex = {};
    siex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    siex.lpAttributeList = m_conpty->attrList;

    std::wstring cmd = L"powershell.exe -NoLogo -NoProfile -NoExit -Command \"[Console]::InputEncoding=[Console]::OutputEncoding=[System.Text.Encoding]::UTF8; Remove-Module PSReadLine -ErrorAction SilentlyContinue\"";
    BOOL ok = CreateProcessW(
        nullptr,
        cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        EXTENDED_STARTUPINFO_PRESENT,
        nullptr,
        nullptr,
        &siex.StartupInfo,
        &m_conpty->pi);

    if (!ok) {
        appendOutputText("ConPTY: CreateProcess failed.\n");
        cleanupConPTY();
        return false;
    }

    // The PTY owns these ends now; close our duplicates.
    CloseHandle(m_conpty->hPtyInRead);
    m_conpty->hPtyInRead = nullptr;
    CloseHandle(m_conpty->hPtyOutWrite);
    m_conpty->hPtyOutWrite = nullptr;

    appendOutputText(QString("Shell started (pid=%1)\n").arg(m_conpty->pi.dwProcessId));
    if (m_pollTimer) {
        m_pollTimer->start();
    }
    resizeConPTY();
    return true;
#else
    return false;
#endif
}

void TerminalWidget::cleanupConPTY()
{
#ifdef Q_OS_WIN
    if (m_pollTimer) {
        m_pollTimer->stop();
    }
    if (!m_conpty) {
        return;
    }

    if (m_conpty->hPipeInWrite) {
        CloseHandle(m_conpty->hPipeInWrite);
        m_conpty->hPipeInWrite = nullptr;
    }
    if (m_conpty->hPipeOutRead) {
        CloseHandle(m_conpty->hPipeOutRead);
        m_conpty->hPipeOutRead = nullptr;
    }
    if (m_conpty->hPtyInRead) {
        CloseHandle(m_conpty->hPtyInRead);
        m_conpty->hPtyInRead = nullptr;
    }
    if (m_conpty->hPtyOutWrite) {
        CloseHandle(m_conpty->hPtyOutWrite);
        m_conpty->hPtyOutWrite = nullptr;
    }
    if (m_conpty->attrList) {
        DeleteProcThreadAttributeList(m_conpty->attrList);
        HeapFree(GetProcessHeap(), 0, m_conpty->attrList);
        m_conpty->attrList = nullptr;
    }
    if (m_conpty->pi.hThread) {
        CloseHandle(m_conpty->pi.hThread);
        m_conpty->pi.hThread = nullptr;
    }
    if (m_conpty->pi.hProcess) {
        CloseHandle(m_conpty->pi.hProcess);
        m_conpty->pi.hProcess = nullptr;
    }
    if (m_conpty->hPC) {
        if (s_closePseudoConsole) {
            s_closePseudoConsole(m_conpty->hPC);
        }
        m_conpty->hPC = nullptr;
    }

    delete m_conpty;
    m_conpty = nullptr;
#endif
}

void TerminalWidget::onProcessReadyRead()
{
    if (!m_proc) return;

    QByteArray data = m_proc->readAll();

    if (!data.isEmpty()) {
        m_pendingOutput.append(data);
        const int maxPending = 1024 * 1024; // 1 MB buffer to avoid UI stalls
        if (m_pendingOutput.size() > maxPending) {
            m_pendingOutput = m_pendingOutput.right(maxPending);
        }
        if (!m_flushTimer->isActive()) {
            m_flushTimer->start(m_flushIntervalMs);
        }
    }
}

void TerminalWidget::pollConPTY()
{
#ifdef Q_OS_WIN
    if (!m_conpty || !m_conpty->hPipeOutRead) {
        return;
    }

    DWORD available = 0;
    if (PeekNamedPipe(m_conpty->hPipeOutRead, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
        const DWORD toRead = (available > 64 * 1024) ? 64 * 1024 : available;
        QByteArray buffer;
        buffer.resize(static_cast<int>(toRead));
        DWORD read = 0;
        if (ReadFile(m_conpty->hPipeOutRead, buffer.data(), toRead, &read, nullptr) && read > 0) {
            buffer.resize(static_cast<int>(read));
            m_pendingOutput.append(buffer);
            const int maxPending = 1024 * 1024;
            if (m_pendingOutput.size() > maxPending) {
                m_pendingOutput = m_pendingOutput.right(maxPending);
            }
            if (!m_flushTimer->isActive()) {
                m_flushTimer->start(m_flushIntervalMs);
            }
        }
    }

    if (m_conpty && m_conpty->pi.hProcess) {
        DWORD wait = WaitForSingleObject(m_conpty->pi.hProcess, 0);
        if (wait == WAIT_OBJECT_0) {
            DWORD exitCode = 0;
            GetExitCodeProcess(m_conpty->pi.hProcess, &exitCode);
            cleanupConPTY();
            onProcessFinished(static_cast<int>(exitCode), QProcess::NormalExit);
        }
    }
#endif
}

void TerminalWidget::flushPendingOutput()
{
    if (m_pendingOutput.isEmpty()) return;

    const int chunkSize = 32 * 1024;
    QByteArray chunk = m_pendingOutput.left(chunkSize);
    m_pendingOutput.remove(0, chunk.size());

    QString decoded;
#ifdef Q_OS_WIN
    if (m_conpty) {
        decoded = QString::fromUtf8(chunk);
    } else {
        decoded = QString::fromLocal8Bit(chunk);
    }
#else
    decoded = QString::fromLocal8Bit(chunk);
#endif
    appendOutputText(decoded);

    if (!m_pendingOutput.isEmpty()) {
        m_flushTimer->start(m_flushIntervalMs);
    }
}

void TerminalWidget::onProcessFinished(int exitCode, QProcess::ExitStatus status)
{
    Q_UNUSED(status)
    appendOutputText(QString("\nProcess finished with code %1\n").arg(exitCode));

    if (m_restartShellOnExit) {
        m_restartShellOnExit = false;
        startShell();
    }
}

void TerminalWidget::writeToProcess(const QByteArray &data)
{
#ifdef Q_OS_WIN
    if (m_conpty && m_conpty->hPipeInWrite) {
        DWORD written = 0;
        WriteFile(m_conpty->hPipeInWrite, data.constData(), static_cast<DWORD>(data.size()), &written, nullptr);
        return;
    }
#endif
    if (!m_proc) return;
    m_proc->write(data);
}

void TerminalWidget::onInterrupt()
{
    sendCtrlCToProcess();
}

void TerminalWidget::sendCtrlCToProcess()
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const bool hardKill = (m_lastInterruptMs != 0 && (nowMs - m_lastInterruptMs) < 800);
    m_lastInterruptMs = nowMs;
    if (hardKill) {
        hardKillProcessTree();
        return;
    }

    // Best-effort: send ETX on stdin (works for some console apps even without a real TTY).
    writeToProcess("\x03");

#ifdef Q_OS_WIN
    if (m_conpty) {
        // ConPTY should translate ETX into Ctrl+C for the attached console app.
        return;
    }
#endif

#ifdef Q_OS_UNIX
    if (!m_proc) return;
    qint64 pid = m_proc->processId();
    if (pid > 0)
    {
        // Send SIGINT to the whole process group (best effort).
        // If the child process is not the group leader, this might not affect grandchildren.
        ::kill(-static_cast<pid_t>(pid), SIGINT); // negative = process group
        appendOutputText("\n[Sent SIGINT to process group]\n");
    }
#else
    if (!m_proc) return;
    // Windows: try GenerateConsoleCtrlEvent to send CTRL_C to the child process group.
    DWORD pid = static_cast<DWORD>(m_proc->processId());
    if (pid == 0) {
        m_proc->kill();
        return;
    }

    // Attach to the child console, send event, then detach.
    // NOTE: AttachConsole only succeeds if the child has a console. Using CREATE_NEW_PROCESS_GROUP
    // on creation increases chances this will work. This is a best-effort approach.
    BOOL attached = AttachConsole(pid);
    if (attached) {
        // Disable Ctrl-C handling in this process so we don't kill ourselves.
        SetConsoleCtrlHandler(NULL, TRUE);
        GenerateConsoleCtrlEvent(CTRL_C_EVENT, pid); // use pid as process group id
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid); // stronger interrupt for stubborn loops
        // Let the child handle it
        Sleep(200);
        SetConsoleCtrlHandler(NULL, FALSE);
        FreeConsole();
        appendOutputText("\n[Sent CTRL+C to process (best-effort)]\n");
    } else {
        // fallback: hard kill the process tree
        hardKillProcessTree();
    }
#endif
}

int TerminalWidget::docEndPos() const
{
    QTextCursor c(m_output->document());
    c.movePosition(QTextCursor::End);
    return c.position();
}

QString TerminalWidget::currentInputText() const
{
    QTextCursor c(m_output->document());
    c.setPosition(m_inputStartPos);
    c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    QString text = c.selectedText();
    text.replace(QChar(0x2029), '\n');
    return text;
}

void TerminalWidget::replaceCurrentInput(const QString &text)
{
    QTextCursor c(m_output->document());
    c.setPosition(m_inputStartPos);
    c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    c.insertText(text);
    m_output->setTextCursor(c);
}

QString TerminalWidget::filterExpectedEcho(const QString &text)
{
    if (m_expectedEcho.isEmpty()) {
        return text;
    }

    QString candidate = m_echoBuffer + text;
    int ci = 0;
    int ei = 0;

    while (ci < candidate.size() && ei < m_expectedEcho.size()) {
        const QChar ch = candidate.at(ci);
        if (ch == '\r') {
            ++ci;
            continue;
        }
        if (ch != m_expectedEcho.at(ei)) {
            // mismatch: keep everything, cancel filtering
            m_expectedEcho.clear();
            m_echoBuffer.clear();
            return candidate;
        }
        ++ci;
        ++ei;
    }

    if (ei == m_expectedEcho.size()) {
        // full echo matched; drop it
        QString remainder = candidate.mid(ci);
        m_expectedEcho.clear();
        m_echoBuffer.clear();
        return remainder;
    }

    // candidate is prefix of expected echo; buffer it and wait for more
    m_echoBuffer = candidate;
    return QString();
}

QString TerminalWidget::stripAnsi(const QString &text)
{
    QString out;
    out.reserve(text.size());

    enum State { Normal, Esc, Csi, Osc, OscEsc };
    State state = static_cast<State>(m_ansiState);

    for (int i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        const ushort u = ch.unicode();

        if (m_lastWasCR) {
            if (ch == '\n') {
                m_lastWasCR = false;
                continue;
            }
            m_lastWasCR = false;
        }

        switch (state) {
        case Normal:
            if (u == 0x1B) { // ESC
                state = Esc;
            } else if (ch == '\r') {
                m_lastWasCR = true;
                out.append('\n');
            } else if (ch == '\n' || ch == '\t') {
                out.append(ch);
            } else if (u >= 0x20) {
                out.append(ch);
            }
            break;
        case Esc:
            if (ch == '[') {
                state = Csi;
                m_csiParam.clear();
            } else if (ch == ']') {
                state = Osc;
            } else if (ch == 'P' || ch == '^' || ch == '_') {
                // DCS, PM, APC: treat like OSC (terminated by ST)
                state = Osc;
            } else {
                state = Normal;
            }
            break;
        case Csi:
            if ((u >= '0' && u <= '9') || ch == ';' || ch == '?') {
                m_csiParam.append(ch);
            } else if (u >= 0x40 && u <= 0x7E) {
                // Final byte
                if (ch == 'J') {
                    // Clear screen (2J or 3J)
                    if (m_csiParam.contains('2') || m_csiParam.contains('3')) {
                        if (m_ignoreNextClear) {
                            m_ignoreNextClear = false;
                        } else {
                            m_clearScreenPending = true;
                        }
                    }
                }
                state = Normal;
            }
            break;
        case Osc:
            if (u == 0x07) { // BEL
                state = Normal;
            } else if (u == 0x1B) {
                state = OscEsc;
            }
            break;
        case OscEsc:
            if (ch == '\\') {
                state = Normal; // ESC \
            } else {
                state = Osc;
            }
            break;
        }
    }

    m_ansiState = static_cast<int>(state);
    return out;
}

void TerminalWidget::resizeConPTY()
{
#ifdef Q_OS_WIN
    if (!m_conpty || !m_conpty->hPC || !s_resizePseudoConsole || !m_output) {
        return;
    }
    QFontMetrics fm(m_output->font());
    int cols = qMax(20, m_output->viewport()->width() / qMax(1, fm.horizontalAdvance('W')));
    int rows = qMax(5, m_output->viewport()->height() / qMax(1, fm.height()));
    COORD size = {static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
    s_resizePseudoConsole(m_conpty->hPC, size);
#endif
}

bool TerminalWidget::isPromptLine(const QString &line) const
{
    QString t = line.trimmed();
    if (t.isEmpty()) return false;
    if (!(t.endsWith('>') || t.endsWith('$'))) return false;
    if (t.startsWith("PS ")) return true;
    if (t.contains(":\\") || t.contains(":/")) return true;
    return false;
}

void TerminalWidget::trimTrailingWhitespace(bool aggressive)
{
    if (!m_output) return;
    QTextDocument *doc = m_output->document();
    int end = docEndPos();
    int pos = end;
    while (pos > 0) {
        QChar ch = doc->characterAt(pos - 1);
        if (ch.isSpace()) {
            --pos;
        } else {
            break;
        }
    }
    if (pos < end) {
        if (!aggressive) {
            if (pos == 0) {
                return;
            }
            QChar last = doc->characterAt(pos - 1);
            if (last != '>' && last != '$') {
                return;
            }
        }
        QTextCursor c(doc);
        c.setPosition(pos);
        c.setPosition(end, QTextCursor::KeepAnchor);
        c.removeSelectedText();
    }
}

void TerminalWidget::appendOutputText(const QString &text)
{
    QString filtered = filterExpectedEcho(text);
    if (filtered.isEmpty()) return;
    filtered = stripAnsi(filtered);
    if (m_atPrompt && filtered.trimmed().isEmpty()) {
        return;
    }
    bool clearedThisChunk = false;
    if (m_clearScreenPending) {
        m_output->setPlainText("");
        m_inputStartPos = 0;
        m_lastPromptLine.clear();
        m_atPrompt = false;
        clearedThisChunk = true;
        int i = 0;
        while (i < filtered.size() && filtered.at(i) == '\n') {
            ++i;
        }
        if (i > 0) {
            filtered = filtered.mid(i);
        }
        if (filtered.isEmpty()) {
            // keep pending until we see real content
            return;
        }
        m_clearScreenPending = false;
        if (QScrollBar *sb = m_output->verticalScrollBar()) {
            sb->setValue(sb->minimum());
        }
        m_output->moveCursor(QTextCursor::Start);
        m_output->ensureCursorVisible();
    }
    if (filtered.isEmpty()) return;

    auto findPromptPos = [](const QString &s) -> int {
        int pos = s.lastIndexOf("PS ");
        if (pos >= 0) {
            return pos;
        }
        // fallback: look for a path-like prompt ending with '>'
        int gt = s.lastIndexOf('>');
        if (gt > 1) {
            int start = s.lastIndexOf('\n', gt);
            start = (start < 0) ? 0 : start + 1;
            return start;
        }
        return -1;
    };

    // If a prompt arrives without a preceding newline, insert one.
    {
        QTextBlock lastBlock = m_output->document()->lastBlock();
        QString lastLine = lastBlock.text();
        if (!lastLine.isEmpty()) {
            int p = findPromptPos(filtered);
            if (p >= 0) {
                if (p > 0 && filtered.at(p - 1) != '\n') {
                    filtered.insert(p, '\n');
                } else if (p == 0 && !filtered.startsWith('\n') && isPromptLine(filtered.left(200))) {
                    filtered.prepend('\n');
                }
            }
        }
    }

    // Drop duplicate prompt lines (happens on startup sometimes).
    {
        if (!clearedThisChunk) {
            int first = filtered.indexOf("PS ");
            int second = (first >= 0) ? filtered.indexOf("PS ", first + 3) : -1;
            if (second > first) {
                int nl = filtered.indexOf('\n', first);
                if (nl < 0 || second < nl) {
                    // two prompts on the same line, keep the last
                    filtered = filtered.left(first) + filtered.mid(second);
                }
            }
            if (!m_lastPromptLine.isEmpty() && m_atPrompt) {
                if (filtered.startsWith(m_lastPromptLine + " ")) {
                    filtered = filtered.mid(m_lastPromptLine.size() + 1);
                }
                QString trimmed = filtered.trimmed();
                if (trimmed == m_lastPromptLine.trimmed()) {
                    return;
                }
            }
        }
    }

    const QString input = currentInputText();

    QTextCursor currentCursor = m_output->textCursor();
    int cursorOffset = currentCursor.position() - m_inputStartPos;
    if (cursorOffset < 0) cursorOffset = 0;
    if (cursorOffset > input.size()) cursorOffset = input.size();

    // Remove the current input from the end, append output, then re-insert input.
    QTextCursor c(m_output->document());
    c.setPosition(m_inputStartPos);
    c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    c.removeSelectedText();

    c.movePosition(QTextCursor::End);
    c.insertText(filtered);

#ifdef Q_OS_WIN
    if (m_conpty) {
        const bool aggressiveTrim = clearedThisChunk || input.isEmpty();
        trimTrailingWhitespace(aggressiveTrim);
    }
#endif

    // If prompt got glued to previous output, split it onto a new line.
    {
        QTextBlock lastBlock = m_output->document()->lastBlock();
        QString line = lastBlock.text();
        int pos = line.lastIndexOf("PS ");
        if (pos > 0) {
            QTextCursor splitCursor(lastBlock);
            splitCursor.setPosition(lastBlock.position() + pos);
            splitCursor.insertText("\n");
        }
    }

    m_inputStartPos = docEndPos();

    if (!input.isEmpty()) {
        c.setPosition(m_inputStartPos);
        c.insertText(input);
    }

    trimOutputIfNeeded();

    QTextCursor newCursor(m_output->document());
    int endPos = docEndPos();
    int targetPos = m_inputStartPos + cursorOffset;
    if (targetPos > endPos) targetPos = endPos;
    newCursor.setPosition(targetPos);
    m_output->setTextCursor(newCursor);
    m_output->ensureCursorVisible();

    {
        QTextBlock lastBlock = m_output->document()->lastBlock();
        QString line = lastBlock.text().trimmed();
        bool looksLikePrompt = false;
        if (isPromptLine(line)) {
            looksLikePrompt = true;
        }
        m_atPrompt = (input.isEmpty() && looksLikePrompt);
        if (looksLikePrompt) {
            m_lastPromptLine = line;
        }
    }
}

void TerminalWidget::trimOutputIfNeeded()
{
    int docChars = m_output->document()->characterCount();
    if (docChars <= m_maxOutputChars) {
        return;
    }

    int removeCount = docChars - m_maxOutputChars;
    if (removeCount > m_inputStartPos) {
        removeCount = m_inputStartPos;
    }
    if (removeCount <= 0) {
        return;
    }

    QTextCursor c(m_output->document());
    c.movePosition(QTextCursor::Start);
    c.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor, removeCount);
    c.removeSelectedText();
    m_inputStartPos -= removeCount;
    if (m_inputStartPos < 0) m_inputStartPos = 0;
}

void TerminalWidget::hardKillProcessTree()
{
#ifdef Q_OS_WIN
    DWORD pid = 0;
    if (m_conpty && m_conpty->pi.dwProcessId != 0) {
        pid = m_conpty->pi.dwProcessId;
    } else if (m_proc) {
        pid = static_cast<DWORD>(m_proc->processId());
    }
    if (pid == 0) return;

    m_restartShellOnExit = true;
    QProcess::startDetached("taskkill", QStringList() << "/T" << "/F" << "/PID" << QString::number(pid));
    QTimer::singleShot(500, this, [this](){
        if (m_conpty && m_conpty->pi.hProcess) {
            TerminateProcess(m_conpty->pi.hProcess, 1);
        }
        if (m_proc && m_proc->state() == QProcess::Running) {
            m_proc->kill();
        }
    });
    appendOutputText("\n[Hard stop: killed process tree]\n");
#else
    if (m_proc) {
        m_proc->terminate();
        QTimer::singleShot(500, this, [this](){
            if (m_proc && m_proc->state() == QProcess::Running) {
                m_proc->kill();
            }
        });
        appendOutputText("\n[Hard stop: terminated process]\n");
    }
#endif
}

void TerminalWidget::setFocusToInput()
{
    QTextCursor c(m_output->document());
    c.movePosition(QTextCursor::End);
    m_output->setTextCursor(c);
    m_output->setFocus();
}

void TerminalWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    resizeConPTY();
}

// Event filter for history handling
bool TerminalWidget::eventFilter(QObject *obj, QEvent *ev)
{
    if (obj == m_output && ev->type() == QEvent::MouseButtonPress) {
        QMouseEvent *me = static_cast<QMouseEvent*>(ev);
        QTextCursor c = m_output->cursorForPosition(me->pos());
        if (c.position() < m_inputStartPos) {
            c.setPosition(docEndPos());
            m_output->setTextCursor(c);
            m_output->ensureCursorVisible();
            return true;
        }
    }

    if (obj == m_output && ev->type() == QEvent::KeyPress) {
        QKeyEvent* ke = static_cast<QKeyEvent*>(ev);

        // Ctrl+C: interrupt
        if (ke->key() == Qt::Key_C && (ke->modifiers() & Qt::ControlModifier)) {
            sendCtrlCToProcess();
            replaceCurrentInput("");
            return true;
        }

        // Enter: commit command
        if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
            QString cmd = currentInputText();
            if (!cmd.isEmpty()) {
                m_history.push_back(cmd);
                m_historyIndex = static_cast<int>(m_history.size());
            }
            const bool isClear =
                (cmd.compare("cls", Qt::CaseInsensitive) == 0) ||
                (cmd.compare("clear", Qt::CaseInsensitive) == 0);
            if (isClear) {
                m_output->setPlainText("");
                m_inputStartPos = 0;
                QTextCursor clearCursor(m_output->document());
                clearCursor.movePosition(QTextCursor::End);
                m_output->setTextCursor(clearCursor);
                m_output->ensureCursorVisible();
                m_clearScreenPending = true;
                m_lastPromptLine.clear();
                m_atPrompt = false;
                m_ignoreNextClear = true;
            }

            if (!cmd.isEmpty()) {
                m_expectedEcho = cmd + "\n";
                m_echoBuffer.clear();
            }

            // finalize the line in the UI (skip local newline for clear; the prompt will redraw)
            if (!isClear) {
                QTextCursor c(m_output->document());
                c.movePosition(QTextCursor::End);
                c.insertText("\n");
                m_output->setTextCursor(c);
                m_inputStartPos = c.position();
            }

            // mark we're no longer idle at a prompt
            m_atPrompt = false;

            // send to process
            QByteArray bytes = cmd.toLocal8Bit();
        #ifdef Q_OS_WIN
            if (m_conpty) {
                bytes.append("\r\n");
            } else {
                bytes.append('\n');
            }
        #else
            bytes.append('\n');
        #endif
            writeToProcess(bytes);
            return true;
        }

        // History (Up/Down)
        if (ke->key() == Qt::Key_Up) {
            if (!m_history.empty()) {
                if (m_historyIndex < 0) {
                    m_historyIndex = static_cast<int>(m_history.size());
                }
                if (m_historyIndex > 0) {
                    --m_historyIndex;
                }
                if (m_historyIndex >= 0 && m_historyIndex < static_cast<int>(m_history.size())) {
                    replaceCurrentInput(m_history[m_historyIndex]);
                }
            }
            return true;
        }
        if (ke->key() == Qt::Key_Down) {
            if (!m_history.empty()) {
                if (m_historyIndex < static_cast<int>(m_history.size()) - 1) {
                    ++m_historyIndex;
                    replaceCurrentInput(m_history[m_historyIndex]);
                } else {
                    m_historyIndex = static_cast<int>(m_history.size());
                    replaceCurrentInput("");
                }
            }
            return true;
        }

        // Normalize cursor to input area
        QTextCursor c = m_output->textCursor();
        if (c.hasSelection() && c.selectionStart() < m_inputStartPos) {
            c.clearSelection();
            c.setPosition(docEndPos());
            m_output->setTextCursor(c);
        }
        if (c.position() < m_inputStartPos) {
            c.setPosition(m_inputStartPos);
            m_output->setTextCursor(c);
        }

        const int endPos = docEndPos();
        const int inputEndPos = endPos;

        // Navigation within the current input
        if (ke->key() == Qt::Key_Left) {
            if (c.position() > m_inputStartPos) {
                c.setPosition(c.position() - 1);
                m_output->setTextCursor(c);
                m_output->ensureCursorVisible();
            }
            return true;
        }
        if (ke->key() == Qt::Key_Right) {
            if (c.position() < inputEndPos) {
                c.setPosition(c.position() + 1);
                m_output->setTextCursor(c);
                m_output->ensureCursorVisible();
            }
            return true;
        }
        if (ke->key() == Qt::Key_Home) {
            c.setPosition(m_inputStartPos);
            m_output->setTextCursor(c);
            m_output->ensureCursorVisible();
            return true;
        }
        if (ke->key() == Qt::Key_End) {
            c.setPosition(inputEndPos);
            m_output->setTextCursor(c);
            m_output->ensureCursorVisible();
            return true;
        }

        // Backspace/Delete inside input
        if (ke->key() == Qt::Key_Backspace) {
            if (c.hasSelection()) {
                if (c.selectionStart() >= m_inputStartPos) {
                    c.removeSelectedText();
                    m_output->setTextCursor(c);
                    m_historyIndex = static_cast<int>(m_history.size());
                }
            } else if (c.position() > m_inputStartPos) {
                c.deletePreviousChar();
                m_output->setTextCursor(c);
                m_historyIndex = static_cast<int>(m_history.size());
            }
            return true;
        }
        if (ke->key() == Qt::Key_Delete) {
            if (c.hasSelection()) {
                if (c.selectionStart() >= m_inputStartPos) {
                    c.removeSelectedText();
                    m_output->setTextCursor(c);
                    m_historyIndex = static_cast<int>(m_history.size());
                }
            } else if (c.position() < inputEndPos) {
                c.deleteChar();
                m_output->setTextCursor(c);
                m_historyIndex = static_cast<int>(m_history.size());
            }
            return true;
        }

        // Printable characters
        QString text = ke->text();
        if (!text.isEmpty() && !(ke->modifiers() & Qt::ControlModifier)) {
            if (c.position() < m_inputStartPos) {
                c.setPosition(m_inputStartPos);
            }
            c.insertText(text);
            m_output->setTextCursor(c);
            m_historyIndex = static_cast<int>(m_history.size());
            return true;
        }
    }

    return QWidget::eventFilter(obj, ev);
}
