#include "app/HintBar.h"

#include <QEvent>
#include <QFontMetricsF>
#include <QPainter>
#include <QPainterPath>

namespace cd {

namespace {

const QString kTitleSep = QString::fromUtf8(" — ");
const QString kChipSep = QString::fromUtf8(" · ");

bool hasMarkup(const QString& s) { return s.contains('[') || s.contains('{'); }

// Key names as they read on a keyboard. Qt maps Ctrl to ⌘ and Alt to ⌥ on macOS, so a hint written
// as [Ctrl]+[Alt] has to say so there: a Mac has its own Control key, and it isn't the one meant.
QString keyLabel(const QString& k) {
#ifdef Q_OS_MACOS
    if (k == "Ctrl") return QString::fromUtf8("⌘");
    if (k == "Alt") return QString::fromUtf8("⌥");
    if (k == "Shift") return QString::fromUtf8("⇧");
#else
    if (k == "Shift") return QString::fromUtf8("⇧ Shift");
#endif
    if (k == "Enter") return QString::fromUtf8("↵ Enter");
    if (k == "Tab") return QString::fromUtf8("⇥ Tab");
    if (k == "Delete") return "Del";
    // The bracket keys can't be written as [ ] in the markup: the tokenizer reads those as its own.
    if (k == "LBracket") return "[";
    if (k == "RBracket") return "]";
    return k;
}

// The hint without its markup, for a plain line and for the tooltip. Keys read as their labels, so the
// tooltip names the same keys the keycaps do rather than the markup's spelling.
QString plainText(const QString& s) {
    QString out;
    for (int i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        const QChar close = c == '[' ? ']' : c == '{' ? '}' : QChar();
        const int j = close.isNull() ? -1 : s.indexOf(close, i + 1);
        if (j > i) {
            const QString tok = s.mid(i + 1, j - i - 1);
            out += c == '[' ? keyLabel(tok) : tok;
            i = j;
        } else {
            out += c;
        }
    }
    return out;
}

// "[1] [2]+{drag} text" → keycaps, plus signs, mouse icons and text pieces of the given style.
void tokenize(const QString& s, HintBar::Piece::Kind textKind, QVector<HintBar::Piece>& out) {
    QString buf;
    auto flush = [&] {
        const QString t = buf.trimmed();
        buf.clear();
        if (t.isEmpty()) return;
        if (t == "+") out.push_back({HintBar::Piece::Plus, t});
        else out.push_back({textKind, t});
    };
    for (int i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        const QChar close = c == '[' ? ']' : c == '{' ? '}' : QChar();
        int j = close.isNull() ? -1 : s.indexOf(close, i + 1);
        if (j > i) {
            flush();
            out.push_back({c == '[' ? HintBar::Piece::Key : HintBar::Piece::Mouse, s.mid(i + 1, j - i - 1)});
            i = j;
        } else {
            buf += c;
        }
    }
    flush();
}

QColor mix(const QColor& a, const QColor& b, double t) {
    return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * t, a.greenF() + (b.greenF() - a.greenF()) * t,
                            a.blueF() + (b.blueF() - a.blueF()) * t);
}

struct Style {
    QFont font, bold, keyFont, mutedFont;
    QColor text, muted, chipBg, chipBorder, keyBg, keyBorder, keyShadow, mouseFill;
};

Style makeStyle(const QWidget* w) {
    Style st;
    const QPalette& pal = w->palette();
    const QColor win = pal.color(QPalette::Window);
    st.text = pal.color(QPalette::WindowText);
    const bool dark = win.lightnessF() < 0.5;
    st.muted = mix(win, st.text, 0.62);
    st.chipBg = mix(win, st.text, dark ? 0.07 : 0.045);
    st.chipBorder = mix(win, st.text, dark ? 0.18 : 0.14);
    st.keyBg = dark ? mix(win, st.text, 0.18) : pal.color(QPalette::Base);
    st.keyBorder = mix(win, st.text, dark ? 0.38 : 0.32);
    st.keyShadow = mix(win, st.text, dark ? 0.05 : 0.42);
    st.mouseFill = pal.color(QPalette::Highlight);
    st.font = w->font();
    st.bold = st.font;
    st.bold.setBold(true);
    st.keyFont = st.font;
    st.keyFont.setPointSizeF(st.font.pointSizeF() > 0 ? st.font.pointSizeF() * 0.86 : 9);
    st.keyFont.setWeight(QFont::DemiBold);
    st.mutedFont = st.font;
    return st;
}

// Draws text with its capitals centred on cy: centring the font's whole height leaves the empty descent
// below the glyphs, so labels sit high (more so with macOS fonts).
void drawCentred(QPainter* p, const QFont& f, double x, double cy, const QString& s) {
    p->setFont(f);
    p->drawText(QPointF(x, cy + QFontMetricsF(f).capHeight() / 2), s);
}

constexpr double kChipPadX = 7, kChipGap = 6, kPieceGap = 3.5, kActionGap = 6, kKeyPadX = 5;

// Width of one piece; when p is given it is also drawn there, vertically centred on cy.
double piece(QPainter* p, const Style& st, const HintBar::Piece& pc, double x, double cy, double keyH) {
    switch (pc.kind) {
    case HintBar::Piece::Key: {
        const QString label = keyLabel(pc.text);
        QFontMetricsF fm(st.keyFont);
        const double w = std::max(keyH, fm.horizontalAdvance(label) + 2 * kKeyPadX);
        if (p) {
            QRectF r(x, cy - keyH / 2, w, keyH);  // the face is centred; its lower edge hangs below
            p->setPen(Qt::NoPen);
            p->setBrush(st.keyShadow);
            p->drawRoundedRect(r.translated(0, 1.5), 3.5, 3.5);  // the keycap's lower edge
            p->setBrush(st.keyBg);
            p->setPen(QPen(st.keyBorder, 1));
            p->drawRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), 3.5, 3.5);
            p->setPen(st.text);
            drawCentred(p, st.keyFont, r.center().x() - fm.horizontalAdvance(label) / 2, cy, label);
        }
        return w;
    }
    case HintBar::Piece::Mouse: {
        // A small mouse with the button in use filled in, then the action's name.
        const double mw = keyH * 0.62, mh = keyH;
        const QString name = QString(pc.text).replace("middle-drag", "middle drag");
        QFontMetricsF fm(st.mutedFont);
        const double w = mw + 4 + fm.horizontalAdvance(name);
        if (p) {
            QRectF body(x + 0.5, cy - mh / 2 + 0.5, mw - 1, mh - 1);
            const double r = mw / 2;
            QPainterPath shape;
            shape.addRoundedRect(body, r, r);
            const double split = body.top() + body.height() * 0.42;
            const bool right = pc.text.startsWith("right");
            const bool middle = pc.text.startsWith("middle") || pc.text == "wheel";
            if (!middle) {
                QPainterPath btn;
                btn.addRect(right ? QRectF(body.center().x(), body.top(), body.width() / 2, split - body.top())
                                  : QRectF(body.left(), body.top(), body.width() / 2, split - body.top()));
                p->setPen(Qt::NoPen);
                p->setBrush(st.mouseFill);
                p->drawPath(shape.intersected(btn));
            }
            p->setBrush(Qt::NoBrush);
            p->setPen(QPen(st.muted, 1.1));
            p->drawPath(shape);
            p->drawLine(QPointF(body.left(), split), QPointF(body.right(), split));
            if (middle) {
                p->setPen(QPen(st.mouseFill, 2, Qt::SolidLine, Qt::RoundCap));
                p->drawLine(QPointF(body.center().x(), body.top() + 2.5), QPointF(body.center().x(), split - 2));
            } else {
                p->drawLine(QPointF(body.center().x(), body.top()), QPointF(body.center().x(), split));
            }
            p->setPen(st.muted);
            drawCentred(p, st.mutedFont, x + mw + 4, cy, name);
        }
        return w;
    }
    case HintBar::Piece::Plus:
    case HintBar::Piece::Muted:
    case HintBar::Piece::Action: {
        const QFont& f = pc.kind == HintBar::Piece::Action ? st.font : st.mutedFont;
        QFontMetricsF fm(f);
        const double w = fm.horizontalAdvance(pc.text);
        if (p) {
            p->setPen(pc.kind == HintBar::Piece::Action ? st.text : st.muted);
            drawCentred(p, f, x, cy, pc.text);
        }
        return w;
    }
    }
    return 0;
}

double chip(QPainter* p, const Style& st, const HintBar::Chip& c, double x, double cy, double keyH) {
    double w = kChipPadX;
    for (int i = 0; i < c.pieces.size(); ++i) {
        if (i > 0) {
            const bool toAction = c.pieces[i].kind == HintBar::Piece::Action && c.pieces[i - 1].kind != HintBar::Piece::Action;
            const bool plus = c.pieces[i].kind == HintBar::Piece::Plus || c.pieces[i - 1].kind == HintBar::Piece::Plus;
            w += toAction ? kActionGap : plus ? 2 : kPieceGap;
        }
        w += piece(nullptr, st, c.pieces[i], 0, 0, keyH);
    }
    w += kChipPadX;
    if (p) {
        const double h = keyH + 8;
        p->setPen(QPen(st.chipBorder, 1));
        p->setBrush(st.chipBg);
        p->drawRoundedRect(QRectF(x + 0.5, cy - h / 2 + 0.5, w - 1, h - 1), 6, 6);
        double px = x + kChipPadX;
        for (int i = 0; i < c.pieces.size(); ++i) {
            if (i > 0) {
                const bool toAction = c.pieces[i].kind == HintBar::Piece::Action && c.pieces[i - 1].kind != HintBar::Piece::Action;
                const bool plus = c.pieces[i].kind == HintBar::Piece::Plus || c.pieces[i - 1].kind == HintBar::Piece::Plus;
                px += toAction ? kActionGap : plus ? 2 : kPieceGap;
            }
            px += piece(p, st, c.pieces[i], px, cy, keyH);
        }
    }
    return w;
}

double keyHeight(const Style& st) { return std::ceil(QFontMetricsF(st.keyFont).height() + 3); }

}  // namespace

HintBar::HintBar(QWidget* parent) : QWidget(parent) {
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
}

HintBar::Hint HintBar::parse(const QString& text) {
    Hint h;
    QString body = text;
    if (!hasMarkup(text)) {
        h.plain = text;
        return h;
    }
    if (int t = text.indexOf(kTitleSep); t >= 0) {
        h.title = text.left(t).trimmed();
        body = text.mid(t + kTitleSep.size());
    }
    QStringList plainParts;
    for (const QString& seg : body.split(kChipSep, Qt::SkipEmptyParts)) {
        Chip c;
        const int colon = seg.indexOf(": ");
        if (colon >= 0) {
            tokenize(seg.left(colon), Piece::Muted, c.pieces);
            c.pieces.push_back({Piece::Action, seg.mid(colon + 2).trimmed()});
        } else {
            tokenize(seg, Piece::Action, c.pieces);
        }
        if (!c.pieces.isEmpty()) h.chips.push_back(c);
        plainParts << plainText(seg).trimmed();
    }
    h.plain = (h.title.isEmpty() ? QString() : h.title + kTitleSep) + plainParts.join(kChipSep);
    return h;
}

void HintBar::setText(const QString& text) {
    if (text == text_) return;
    text_ = text;
    hint_ = parse(text);
    setToolTip(hint_.chips.isEmpty() ? QString() : hint_.plain);
    update();
}

QSize HintBar::sizeHint() const {
    const Style st = makeStyle(this);
    return QSize(200, int(keyHeight(st)) + 12);
}

QSize HintBar::minimumSizeHint() const { return QSize(0, sizeHint().height()); }

void HintBar::changeEvent(QEvent* e) {
    if (e->type() == QEvent::PaletteChange || e->type() == QEvent::FontChange) update();
    QWidget::changeEvent(e);
}

void HintBar::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const Style st = makeStyle(this);
    const double cy = height() / 2.0, keyH = keyHeight(st);
    const double right = width() - 4;
    double x = 2;

    if (hint_.chips.isEmpty()) {
        p.setFont(st.font);
        p.setPen(st.text);
        const QString s = QFontMetricsF(st.font).elidedText(hint_.plain, Qt::ElideRight, right - x);
        p.drawText(QRectF(x, 0, right - x, height()), Qt::AlignLeft | Qt::AlignVCenter, s);
        return;
    }
    if (!hint_.title.isEmpty()) {
        QFontMetricsF fm(st.bold);
        p.setPen(st.text);
        const double w = fm.horizontalAdvance(hint_.title);
        drawCentred(&p, st.bold, x, cy, hint_.title);
        x += w + 10;
    }
    const QString more = QString::fromUtf8("…");
    const double moreW = QFontMetricsF(st.font).horizontalAdvance(more) + kChipGap;
    for (int i = 0; i < hint_.chips.size(); ++i) {
        const double w = chip(nullptr, st, hint_.chips[i], 0, cy, keyH);
        const bool last = i + 1 == hint_.chips.size();
        if (x + w > right - (last ? 0 : moreW)) {
            p.setFont(st.font);
            p.setPen(st.muted);
            p.drawText(QRectF(x, 0, moreW, height()), Qt::AlignLeft | Qt::AlignVCenter, more);
            break;
        }
        chip(&p, st, hint_.chips[i], x, cy, keyH);
        x += w + kChipGap;
    }
}

}  // namespace cd
