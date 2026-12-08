#pragma once

#include <QString>
#include <QVector>
#include <QWidget>

namespace cd {

// The status bar's hint line. A hint written as "Title — keys: action · keys: action" is drawn as a bold
// title followed by one rounded box per action, with [k] as a keycap and {drag} / {click} / {right-click} /
// {wheel} / {middle-drag} as a small mouse icon. Text without that markup is shown as a plain message.
class HintBar : public QWidget {
    Q_OBJECT
public:
    struct Piece {
        enum Kind { Key, Mouse, Plus, Muted, Action } kind;
        QString text;
    };
    struct Chip {
        QVector<Piece> pieces;
    };
    struct Hint {
        QString title;          // empty when there is none
        QVector<Chip> chips;    // empty for a plain message
        QString plain;          // the message without markup, for plain display and the tooltip
    };

    explicit HintBar(QWidget* parent = nullptr);

    static Hint parse(const QString& text);

    void setText(const QString& text);
    QString text() const { return text_; }

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent*) override;
    void changeEvent(QEvent* e) override;

private:
    QString text_;
    Hint hint_;
};

}  // namespace cd
