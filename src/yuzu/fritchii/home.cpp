// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/fritchii/home.h"

#include <algorithm>
#include <QKeyEvent>
#include <QAction>
#include <QContextMenuEvent>
#include <QStyledItemDelegate>
#include <QLineEdit>
#include <QListWidget>
#include "yuzu/fritchii/launch_art.h"
#include <set>
#include <vector>

#include <QApplication>
#include <QBoxLayout>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QLabel>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTimer>
#include <QToolButton>

#include "qt_common/game_list/game_list_p.h"
#include "yuzu/fritchii/fritchii_ui.h"
#include "yuzu/fritchii/saves_window.h"

namespace FritchiiUi {
namespace {

constexpr u64 OcarinaOfTime = 0x0400486024DEC000ULL;
constexpr int CoverSize = 200;
constexpr int TileIcon = 72;
constexpr int MaxTiles = 7;

struct Game {
    QString title;
    QString path;
    u64 program_id = 0;
    QPixmap icon;
    QString format;
    QString time;
    u64 seconds{};
    bool fallback{};
};

QPixmap Rounded(const QPixmap& source, int size, int radius) {
    const qreal ratio = qApp->devicePixelRatio();
    QPixmap out(QSize(size, size) * ratio);
    out.setDevicePixelRatio(ratio);
    out.fill(Qt::transparent);
    {
        QPainter painter(&out);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        QPainterPath clip;
        clip.addRoundedRect(QRectF(0, 0, size, size), radius, radius);
        painter.setClipPath(clip);
        if (source.isNull()) {
            painter.fillRect(QRect(0, 0, size, size), QColor(0x23, 0x28, 0x32));
        } else {
            painter.drawPixmap(QRect(0, 0, size, size), source);
        }
    }
    return out;
}

/// True for a missing or fully transparent icon (some dumps have none).
bool IsBlank(const QPixmap& pixmap) {
    if (pixmap.isNull()) {
        return true;
    }
    const QImage image = pixmap.toImage();
    const int step_x = std::max(1, image.width() / 16);
    const int step_y = std::max(1, image.height() / 16);
    for (int y = 0; y < image.height(); y += step_y) {
        for (int x = 0; x < image.width(); x += step_x) {
            if (qAlpha(image.pixel(x, y)) != 0) {
                return false;
            }
        }
    }
    return true;
}

/// A cover the player put next to the game file: "<file name>.png" or "icon.png" (the same files
/// Game Settings > Detect Icon looks at first). Read only; the game file is never changed.
QPixmap LocalCover(const QString& game_path) {
    const QFileInfo info(game_path);
    const QDir dir = info.absoluteDir();
    for (const QString& base : {info.completeBaseName(), QStringLiteral("icon")}) {
        for (const char* ext : {".png", ".jpg", ".jpeg", ".webp"}) {
            const QFileInfo candidate(dir.filePath(base + QLatin1String(ext)));
            if (!candidate.isFile() || candidate.size() > 16 * 1024 * 1024) {
                continue;
            }
            QPixmap pixmap;
            if (pixmap.load(candidate.filePath())) {
                return pixmap;
            }
        }
    }
    return {};
}

std::vector<Game> CollectGames(QStandardItemModel* model, const QPixmap& fallback) {
    std::vector<Game> games;
    std::set<QString> seen;
    if (!model) {
        return games;
    }
    const auto add = [&](const QStandardItem* item) {
        if (item->data(GameListItem::TypeRole).toInt() !=
            static_cast<int>(GameListItemType::Game)) {
            return;
        }
        const QString path = item->data(GameListItemPath::FullPathRole).toString();
        if (path.isEmpty() || !seen.insert(path).second) {
            return;
        }
        Game game;
        game.path = path;
        game.program_id = item->data(GameListItemPath::ProgramIdRole).toULongLong();
        game.title = item->data(GameListItemPath::TitleRole).toString();
        if (game.title.isEmpty()) {
            game.title = QFileInfo(path).completeBaseName();
        }
        if (Launch::Modern()) {
            game.format=item->data(GameListItemPath::FileTypeRole).toString();
            const auto time=item->index().siblingAtColumn(3);
            game.seconds=time.data(GameListItemPlayTime::PlayTimeRole).toULongLong();
            if(game.seconds) game.time=QObject::tr("%1 played").arg(time.data().toString());
            game.icon=Launch::Artwork(game.program_id,false);
        }
        const QByteArray icon_data = item->data(GameListItemPath::IconDataRole).toByteArray();
        if (game.icon.isNull() && !game.icon.loadFromData(icon_data)) {
            game.icon = item->data(Qt::DecorationRole).value<QPixmap>();
        }
        if (IsBlank(game.icon)) {
            game.icon = LocalCover(path);
        }
        if (IsBlank(game.icon)) {
            // No icon in the dump and none next to it: Fritchii's own icon, not an empty square.
            game.icon = fallback;
            game.fallback=true;
        }
        games.push_back(std::move(game));
    };
    for (int row = 0; row < model->rowCount(); ++row) {
        const QStandardItem* top = model->item(row);
        if (!top) {
            continue;
        }
        if (top->hasChildren()) {
            for (int child = 0; child < top->rowCount(); ++child) {
                add(top->child(child));
            }
        } else {
            add(top);
        }
    }
    return games;
}

class Library final : public QWidget {
public:
    explicit Library(QMainWindow* owner, const HomeHooks& actions, std::function<void()> show_list)
        : window(owner), hooks(actions) {
        setObjectName(QStringLiteral("HeadchiiLibrary"));
        setStyleSheet(QStringLiteral(R"(
            QWidget#HeadchiiLibrary QLabel { background: transparent; color: #f6f8ff; }
            QWidget#HeadchiiLibrary QPushButton, QWidget#HeadchiiLibrary QLineEdit {
                background: rgba(27,37,54,212); color: #f3f6ff;
                border: 1px solid rgba(174,211,255,38); border-radius: 11px;
                padding: 0 14px; font-size: 14px; font-weight: 500;
            }
            QWidget#HeadchiiLibrary QPushButton:hover { background: #303e55; }
            QWidget#HeadchiiLibrary QPushButton:pressed { background: #213657; }
            QWidget#HeadchiiLibrary QPushButton:focus, QWidget#HeadchiiLibrary QLineEdit:focus {
                border: 1px solid #85b7ff;
            }
            QWidget#HeadchiiLibrary QPushButton#Launch {
                background: qlineargradient(x1:0,y1:0,x2:1,y2:1,stop:0 #96d6ff,stop:1 #5b9bff);
                color: #06162c; border: 0;
                font-size: 17px; font-weight: 700; border-radius: 13px; padding: 0 30px;
            }
            QWidget#HeadchiiLibrary QPushButton#Launch:hover { background: #86b7ff; }
            QWidget#HeadchiiLibrary QPushButton#Launch:focus { border: 2px solid white; }
            QWidget#HeadchiiLibrary QPushButton#Circle { padding: 0; }
            QWidget#HeadchiiLibrary QPushButton#More { padding: 0; border-radius: 13px; font-size: 15px; }
            QWidget#HeadchiiLibrary QLabel#Meta { color: #b4c4dc; }
            QWidget#HeadchiiLibrary QLabel#Platform { color: #a4d5ff; }
            QWidget#HeadchiiLibrary QLabel#GameCount { color: #acd5ff; background: #17283f; border-radius: 8px; padding: 3px 9px; }
            QWidget#HeadchiiLibrary QListWidget { border: none; background: transparent; outline: none; }
        )"));
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(32,15,32,12);
        layout->setSpacing(0);
        const auto label = [this](const QString& text, int size, QFont::Weight weight) {
            auto* view = new QLabel(text,this);
            view->setTextFormat(Qt::PlainText);
            view->setFont(Launch::Font(size,weight));
            return view;
        };
        auto* top = new QHBoxLayout;
        top->setSpacing(8);
        auto* logo = label({},16,QFont::Medium);
        const qreal scale = devicePixelRatioF();
        QPixmap avatar(qRound(36*scale),qRound(36*scale));
        avatar.setDevicePixelRatio(scale);
        avatar.fill(Qt::transparent);
        {
            QPainter painter(&avatar);
            Launch::Cover(painter,QRectF(0,0,36,36),window->windowIcon().pixmap(QSize(64,64),scale),11);
        }
        logo->setPixmap(avatar);
        top->addWidget(logo);
        auto* wordmark = label({},24,QFont::Bold);
        wordmark->setTextFormat(Qt::RichText);
        wordmark->setText(QStringLiteral("Headch<span style='color:#79c4ff'>ii</span>"));
        wordmark->setAccessibleName(QStringLiteral("Headchii"));
        top->addWidget(wordmark);
        top->addStretch();
        auto* add = Button(top,{},QStringLiteral("plus"),tr("Add folder"));
        auto* saves = Button(top,tr("Saves"),QStringLiteral("list"));
        auto* settings = Button(top,tr("Settings"),QStringLiteral("settings"));
        auto* tools = Button(top,tr("Tools && help"),QStringLiteral("menu"));
        connect(add,&QPushButton::clicked,this,[this] { hooks.add_folder(); });
        connect(saves,&QPushButton::clicked,this,[this] { ShowSavesWindow(window,hooks.emulation_running); });
        connect(settings,&QPushButton::clicked,this,[this] { hooks.open_settings(); });
        auto* menus = new QMenu(tools);
        for (auto* menu : hooks.classic_menus)
            menus->addMenu(menu);
        menus->addSeparator();
        menus->addAction(Icon(QStringLiteral("community"),16),tr("Discord"),this,[]{ OpenDiscord(); });
        menus->addAction(Icon(QStringLiteral("heart"),16),tr("Support Headchii"),this,[]{OpenHeadchiiDonate();});
        menus->addAction(Icon(QStringLiteral("coffee"),16),tr("Support Frizti (Fritchii)"),this,[]{OpenDonate();});
        connect(tools,&QPushButton::clicked,this,[tools,menus] {
            menus->popup(tools->mapToGlobal(QPoint(tools->width()-menus->sizeHint().width(),tools->height()+6)));
        });
        layout->addLayout(top);
        layout->addStretch(2);
        platform = label({},13,QFont::DemiBold);
        platform->setObjectName(QStringLiteral("Platform"));
        platform->setIndent(22);
        layout->addWidget(platform);
        layout->addSpacing(7);
        title = label({},36,QFont::Bold);
        title->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
        layout->addWidget(title);
        layout->addSpacing(17);
        auto* actions_row = new QHBoxLayout;
        actions_row->setSpacing(12);
        // Keep the library toolbar still when a search hides both action buttons.
        actions_row->addStrut(44);
        play = Button(actions_row,tr("Play"),{});
        play->setObjectName(QStringLiteral("Launch"));
        play->setFixedHeight(44);
        connect(play,&QPushButton::clicked,this,[this]{ Start(); });
        more = Button(actions_row,QStringLiteral("â€¢â€¢â€¢"),{},tr("Game options"));
        more->setObjectName(QStringLiteral("More"));
        more->setFixedSize(44,44);
        connect(more,&QPushButton::clicked,this,[this]{
            GameMenu(more->mapToGlobal(QPoint(0,more->height()+4)));
        });
        meta = label({},14,QFont::Medium);
        meta->setObjectName(QStringLiteral("Meta"));
        meta->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        actions_row->addWidget(meta,1);
        layout->addLayout(actions_row);
        layout->addStretch(2);
        auto* bar = new QHBoxLayout;
        bar->setSpacing(10);
        bar->addWidget(label(tr("Library"),20,QFont::DemiBold));
        count = label({},13,QFont::DemiBold);
        count->setObjectName(QStringLiteral("GameCount"));
        bar->addWidget(count);
        bar->addStretch(1);
        search = new QLineEdit(this);
        search->setFixedHeight(36);
        search->setMinimumWidth(120);
        search->setMaximumWidth(310);
        search->setPlaceholderText(tr("Search games"));
        search->setAccessibleName(tr("Search games"));
        search->setClearButtonEnabled(true);
        bar->addWidget(search,3);
        sort = Button(bar,tr("Name  â†“"),{});
        sort->setToolTip(tr("Sort games"));
        auto* library_list = Button(bar,{},QStringLiteral("list"),tr("All games"));
        connect(library_list,&QPushButton::clicked,this,std::move(show_list));
        auto* options = new QMenu(sort);
        for (const auto& name : {tr("Name  â†“"), tr("Name  â†‘"), tr("Play time")}) {
            const int order = options->actions().size();
            options->addAction(name,this,[this,order,name]{
                sort->setText(name);
                ordering = order;
                Populate();
            });
        }
        connect(sort,&QPushButton::clicked,this,[options,this]{
            options->popup(sort->mapToGlobal(QPoint(0,sort->height()+4)));
        });
        layout->addLayout(bar);
        layout->addSpacing(12);
        grid = new QListWidget(this);
        grid->setAccessibleName(tr("Game library"));
        grid->setViewMode(QListView::IconMode);
        grid->setMovement(QListView::Static);
        grid->setResizeMode(QListView::Adjust);
        grid->setUniformItemSizes(true);
        grid->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        grid->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        grid->setSelectionMode(QAbstractItemView::SingleSelection);
        grid->setContextMenuPolicy(Qt::CustomContextMenu);
        grid->setItemDelegate(new Card(grid));
        grid->setMinimumHeight(110);
        grid->installEventFilter(this);
        grid->viewport()->setAutoFillBackground(false);
        grid->setMouseTracking(true);
        grid->viewport()->setCursor(Qt::PointingHandCursor);
        connect(grid,&QListWidget::currentItemChanged,this,[this](QListWidgetItem* item){
            if (item) {
                const int index=item->data(Qt::UserRole).toInt();
                selected = games[index].path;
                Present(&games[index]);
            }
        });
        connect(grid,&QListWidget::itemActivated,this,[this](QListWidgetItem* item){
            grid->setCurrentItem(item); Start();
        });
        connect(grid,&QListWidget::customContextMenuRequested,this,[this](QPoint pos){
            if (auto* item=grid->itemAt(pos)) {
                grid->setCurrentItem(item);
                GameMenu(grid->viewport()->mapToGlobal(pos));
            }
        });
        layout->addWidget(grid,10);
        empty = label({},15,QFont::Medium);
        empty->setObjectName(QStringLiteral("Meta"));
        empty->setAlignment(Qt::AlignCenter);
        empty->setMinimumHeight(110);
        layout->addWidget(empty,10);
        connect(search,&QLineEdit::textChanged,this,[this]{Populate();});
        connect(search,&QLineEdit::returnPressed,this,[this]{if (grid->count()==1) Start();});
        // Route the user's existing filter shortcut only while the library owns the page.
        // A second Ctrl+F registration would make both shortcuts ambiguous.
        if (auto* filter = window->findChild<QAction*>(QStringLiteral("action_Show_Filter_Bar"))) {
            filter->installEventFilter(this);
        }
        search->installEventFilter(this);
    }

    void Reload() {
        games = CollectGames(hooks.model,window->windowIcon().pixmap(256));
        if (selected.isEmpty()) {
            for (const auto& game : games) {
                if (game.program_id == OcarinaOfTime) { selected=game.path; break; }
            }
        }
        Populate();
    }

protected:
    bool eventFilter(QObject* object, QEvent* event) override {
        if (object == search &&
            (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress) &&
            search->hasFocus() && !hooks.emulation_running()) {
            auto* key = static_cast<QKeyEvent*>(event);
            if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier) {
                key->accept();
                if (event->type() == QEvent::KeyPress && !key->isAutoRepeat()) {
                    search->clear();
                    if (grid->isVisible())
                        grid->setFocus(Qt::ShortcutFocusReason);
                }
                return true;
            }
        }
        // The title and toolbar can change height without resizing the window.
        // Keep a whole row visible, including the selection outline and gutters.
        if (object == grid && event->type() == QEvent::Resize) {
            const int cell = std::clamp(grid->contentsRect().height() - 2, 1, 224);
            if (grid->gridSize().height() != cell)
                grid->setGridSize(QSize(cell, cell));
        }
        if (event->type()==QEvent::Shortcut && isVisible() && !hooks.emulation_running() &&
            object->objectName()==QStringLiteral("action_Show_Filter_Bar")) {
            search->setFocus(Qt::ShortcutFocusReason);
            search->selectAll();
            return true;
        }
        return QWidget::eventFilter(object,event);
    }

    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        UpdateTitle();
    }

    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(rect(),Launch::Ink());
        const int divider = search->y()-12;
        if (divider <= 0)
            return;
        Launch::Backdrop(p,QRect(0,0,width(),divider),banner,false);
        QRadialGradient blue(QPointF(0,divider),std::max(1,width()*2/3));
        blue.setColorAt(0,QColor(52,132,249,61));
        blue.setColorAt(1,Qt::transparent);
        p.fillRect(0,0,width(),divider,blue);
        QLinearGradient line(0,0,width(),0);
        line.setColorAt(0,QColor(110,188,255,120));
        line.setColorAt(1,QColor(110,188,255,16));
        p.fillRect(0,divider,width(),1,line);

        // Echo the two blue strokes of the wordmark next to the format.
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(QColor(121,196,255),3,Qt::SolidLine,Qt::RoundCap));
        const QPoint origin = platform->geometry().topLeft()+QPoint(2,platform->height()/2);
        for (int x : {0,7})
            p.drawLine(origin+QPoint(x,5),origin+QPoint(x+3,-5));
    }

    void contextMenuEvent(QContextMenuEvent* event) override {
        if (event->pos().y()<search->y())
            GameMenu(event->globalPos());
    }

private:
    class Card final : public QStyledItemDelegate {
    public:
        explicit Card(QListWidget* parent) : QStyledItemDelegate(parent), view(parent) {}
        QSize sizeHint(const QStyleOptionViewItem&,const QModelIndex&) const override {
            return view->gridSize();
        }
        void paint(QPainter* p,const QStyleOptionViewItem& opt,const QModelIndex& idx) const override {
            p->save();
            const QRect area = opt.rect.adjusted(7,7,-9,-9);
            const bool active = opt.state.testFlag(QStyle::State_Selected);
            const bool hovered = opt.state.testFlag(QStyle::State_MouseOver);
            if (active || hovered) {
                p->setRenderHint(QPainter::Antialiasing);
                p->setBrush(Qt::NoBrush);
                if (active) {
                    p->setPen(QPen(QColor(91,155,255,40),6));
                    p->drawRoundedRect(area.adjusted(-4,-4,4,4),20,20);
                }
                p->setPen(QPen(active ? QColor(117,190,255) : QColor(145,172,216),active ? 3 : 2));
                p->drawRoundedRect(area.adjusted(-4,-4,4,4),20,20);
            }
            Launch::Cover(*p,area,idx.data(Qt::DecorationRole).value<QPixmap>(),16);
            if (idx.data(Qt::UserRole+1).toBool()) {
                p->setPen(Qt::white);
                p->setFont(Launch::Font(13));
                p->fillRect(area.adjusted(0,area.height()-34,0,-6),QColor(8,11,17,215));
                p->drawText(area.adjusted(5,area.height()-34,-5,-6),Qt::AlignCenter,
                    p->fontMetrics().elidedText(idx.data().toString(),Qt::ElideRight,area.width()-12));
            }
            p->restore();
        }
    private:
        QListWidget* view;
    };

    QPushButton* Button(QHBoxLayout* line,const QString& text,const QString& icon,
                        const QString& tip={}) {
        auto* button = new QPushButton(text,this);
        if (!icon.isEmpty()) {
            button->setIcon(IconTinted(icon,QColor(222,232,251),18));
            button->setIconSize(QSize(18,18));
        }
        button->setCursor(Qt::PointingHandCursor);
        button->setFixedHeight(36);
        if (text.isEmpty()) {
            button->setFixedWidth(36);
            button->setObjectName(QStringLiteral("Circle"));
        }
        if (!tip.isEmpty()) {
            button->setToolTip(tip);
            button->setAccessibleName(tip);
        }
        line->addWidget(button);
        return button;
    }

    void Populate() {
        const QSignalBlocker blocked(grid);
        grid->clear();
        const auto query=search->text().trimmed();
        std::vector<int> order;
        for (int i=0;i<static_cast<int>(games.size());++i)
            if (games[i].title.contains(query,Qt::CaseInsensitive)) order.push_back(i);
        std::stable_sort(order.begin(),order.end(),[this](int a,int b){
            if (ordering==2 && games[a].seconds!=games[b].seconds)
                return games[a].seconds>games[b].seconds;
            const auto cmp=games[a].title.localeAwareCompare(games[b].title);
            return ordering==1 ? cmp>0 : cmp<0;
        });
        int current=0;
        for (const auto i:order) {
            const auto& game=games[i];
            if (game.path==selected) current=grid->count();
            auto* tile=new QListWidgetItem(game.title,grid);
            tile->setData(Qt::UserRole,i);
            tile->setData(Qt::UserRole+1,game.fallback);
            tile->setData(Qt::DecorationRole,game.icon);
            tile->setToolTip(game.title);
        }
        const int n = grid->count();
        count->setText(n==1 ? tr("1 game") : tr("%1 games").arg(n));
        empty->setVisible(!n);
        grid->setVisible(n!=0);
        sort->setEnabled(n>1);
        empty->setText(games.empty() ? tr("Games from your folders will appear here.") :
                       tr("No matches. Try another title or clear the search."));
        if (n) {
            grid->setCurrentRow(current);
            grid->scrollToItem(grid->currentItem());
            const auto& game=games[order[current]];
            if (query.isEmpty()) selected=game.path;
            Present(&game);
        } else {
            Present(nullptr);
        }
    }

    void Present(const Game* game) {
        more->setVisible(game);
        play->setVisible(game || games.empty());
        play->setText(game ? tr("Play") : tr("Add folder"));
        play->setIcon(Glyph(game ? QStringLiteral("play") : QStringLiteral("plus"),0x071833,18));
        play->setIconSize(QSize(18,18));
        heading = game ? game->title : games.empty()?tr("Add your games"):tr("No games found");
        platform->setText(game ? game->format.toUpper() : tr("HEADCHII"));
        meta->setText(game ? game->time : QString{});
        banner = game ? Launch::Artwork(game->program_id,true) : QPixmap{};
        UpdateTitle();
        update();
    }

    void UpdateTitle() {
        QFont font=Launch::Font(std::clamp(width()/25,24,48),QFont::Bold);
        const int available=std::max(100,width()-72);
        while (font.pixelSize()>24 && QFontMetrics(font).horizontalAdvance(heading)>available)
            font.setPixelSize(font.pixelSize()-1);
        title->setFont(font);
        title->setText(QFontMetrics(font).elidedText(heading,Qt::ElideRight,available));
        title->setToolTip(heading);
    }
    void Start() {
        if (auto* item=grid->currentItem()) {
            const auto& game=games[item->data(Qt::UserRole).toInt()];
            const auto path=game.path;
            hooks.play(path,game.program_id);
        } else if (games.empty()) {
            hooks.add_folder();
        }
    }
    void GameMenu(QPoint at) {
        if (!grid->currentItem()) return;
        const Game game=games[grid->currentItem()->data(Qt::UserRole).toInt()];
        QMenu menu;
        hooks.game_menu(menu,game.program_id,game.path.toStdString());
        menu.addSeparator();
        menu.addAction(tr("Delete Shader Cache..."), &menu,[this,id=game.program_id]{
            hooks.delete_shader_cache(id);
        });
        menu.exec(at);
    }
    QMainWindow* window;
    HomeHooks hooks;
    QLineEdit* search{};
    QPushButton *sort{}, *play{}, *more{};
    QLabel *title{}, *meta{}, *platform{}, *count{}, *empty{};
    QListWidget* grid{};
    QString heading,selected;
    QPixmap banner;
    std::vector<Game> games;
    int ordering{};
};


} // namespace

Home::Home(QMainWindow* window_, QBoxLayout* central, QWidget* game_list_, QWidget* placeholder_,
           HomeHooks hooks_)
    : QObject(window_), window{window_}, game_list{game_list_}, placeholder{placeholder_},
      hooks{std::move(hooks_)} {
    // The classic menus live behind the rail's menu button. A zero-height bar keeps every
    // shortcut working and stays out of the way when fullscreen shows the bar again.
    window->menuBar()->setFixedHeight(0);

    rail = MakeRail();
    if (Launch::Modern()) {
        rail->hide();
        page=new Library(window,hooks,[this]{ShowList();});
    } else {
        page = MakePage();
    }
    central->insertWidget(0, rail);
    central->addWidget(page, 1);

    game_list->installEventFilter(this);
    placeholder->installEventFilter(this);

    refresh_timer = new QTimer(this);
    refresh_timer->setSingleShot(true);
    refresh_timer->setInterval(150);
    connect(refresh_timer, &QTimer::timeout, this, &Home::Refresh);
    if (hooks.model) {
        const auto later = [this] { refresh_timer->start(); };
        connect(hooks.model, &QAbstractItemModel::rowsInserted, this, later);
        connect(hooks.model, &QAbstractItemModel::rowsRemoved, this, later);
        connect(hooks.model, &QAbstractItemModel::modelReset, this, later);
        connect(hooks.model, &QAbstractItemModel::dataChanged, this, later);
    }
    QTimer::singleShot(0, this, &Home::Restore);
}

QToolButton* Home::RailButton(const QString& icon, const QString& tip) {
    auto* button = new QToolButton(rail);
    button->setObjectName(QStringLiteral("FritchiiRailButton"));
    button->setIcon(Icon(icon, 22));
    button->setIconSize(QSize(22, 22));
    button->setToolTip(tip);
    button->setCursor(Qt::PointingHandCursor);
    button->setFocusPolicy(Qt::NoFocus);
    return button;
}

QWidget* Home::MakeRail() {
    rail = new QWidget;
    rail->setObjectName(QStringLiteral("FritchiiRail"));
    rail->setAttribute(Qt::WA_StyledBackground);
    rail->setFixedWidth(64);
    auto* layout = new QVBoxLayout(rail);
    layout->setContentsMargins(11, 16, 11, 16);
    layout->setSpacing(8);

    library_button = RailButton(QStringLiteral("library"), tr("Library"));
    library_button->setCheckable(true);
    connect(library_button, &QToolButton::clicked, this, &Home::ShowHome);

    QToolButton* settings = RailButton(QStringLiteral("settings"), tr("Settings"));
    connect(settings, &QToolButton::clicked, this, [this] { hooks.open_settings(); });

    QToolButton* help = RailButton(QStringLiteral("help"), tr("Help"));
    connect(help, &QToolButton::clicked, this, [this, help] {
        if (hooks.help_menu) {
            hooks.help_menu->exec(help->mapToGlobal(QPoint(help->width() + 8, 0)));
        }
    });

    auto* classic = new QMenu(rail);
    for (QMenu* menu : hooks.classic_menus) {
        classic->addMenu(menu);
    }
    QToolButton* menu_button = RailButton(QStringLiteral("menu"), tr("Menu"));
    connect(menu_button, &QToolButton::clicked, this, [classic, menu_button] {
        const QSize size = classic->sizeHint();
        classic->exec(menu_button->mapToGlobal(
            QPoint(menu_button->width() + 8, menu_button->height() - size.height())));
    });

    // Discord and the support buttons are on the home page itself (MakePage), with their names.
    layout->addWidget(library_button);
    layout->addWidget(settings);
    layout->addWidget(help);
    layout->addStretch(1);
    layout->addWidget(menu_button);
    return rail;
}

QWidget* Home::MakePage() {
    page = new QWidget;
    page->setObjectName(QStringLiteral("FritchiiHome"));
    page->setAttribute(Qt::WA_StyledBackground);
    page->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(page, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        if (hero_path.isEmpty()) {
            return;
        }
        // The game list's full menu (modders use its folders and dumps), then Delete Shader Cache.
        QMenu menu;
        if (hooks.game_menu) {
            hooks.game_menu(menu, hero_id, hero_path.toStdString());
        } else {
            menu.addAction(tr("Game Settings..."), &menu, [this] {
                hooks.game_settings(hero_id, hero_path.toStdString());
            });
        }
        menu.addSeparator();
        menu.addAction(tr("Delete Shader Cache..."), &menu,
                       [this] { hooks.delete_shader_cache(hero_id); });
        menu.exec(page->mapToGlobal(pos));
    });

    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(56, 24, 56, 36);
    layout->setSpacing(0);

    // Top-right home page action buttons.
    auto* links = new QHBoxLayout;
    links->setSpacing(10);
    links->addStretch(1);
    // v5.8.3: the Saves window (export, import, copy between Fritchii, Eden and Lichii).
    auto* saves = new QPushButton(Icon(QStringLiteral("list"), 18), tr("Saves"), page);
    saves->setObjectName(QStringLiteral("FritchiiLink"));
    saves->setIconSize(QSize(18, 18));
    saves->setCursor(Qt::PointingHandCursor);
    saves->setFocusPolicy(Qt::NoFocus);
    connect(saves, &QPushButton::clicked, this, [this] {
        ShowSavesWindow(window, hooks.emulation_running);
    });
    links->addWidget(saves);
    auto* discord = new QPushButton(Icon(QStringLiteral("community"), 18), tr("Discord"), page);
    discord->setObjectName(QStringLiteral("FritchiiLink"));
    discord->setIconSize(QSize(18, 18));
    discord->setCursor(Qt::PointingHandCursor);
    discord->setFocusPolicy(Qt::NoFocus);
    connect(discord, &QPushButton::clicked, this, [] { OpenDiscord(); });
    links->addWidget(discord);
    // Buy Me a Coffee (owner, 2026-11-12): the support link in its own yellow, so it is seen.
    auto* coffee = new QPushButton(IconTinted(QStringLiteral("coffee"), QColor(0x1b, 0x1b, 0x1f), 18),
                                   tr("Support Frizti (Fritchii)"), page);
    coffee->setObjectName(QStringLiteral("FritchiiCoffee"));
    coffee->setIconSize(QSize(18, 18));
    coffee->setCursor(Qt::PointingHandCursor);
    coffee->setFocusPolicy(Qt::NoFocus);
    connect(coffee, &QPushButton::clicked, this, [] { OpenDonate(); });
    links->addWidget(coffee);
    auto* support_headchii =
        new QPushButton(IconTinted(QStringLiteral("heart"), QColor(0x07, 0x18, 0x33), 18),
                        tr("Support Headchii"), page);
    support_headchii->setObjectName(QStringLiteral("FritchiiSupportHeadchii"));
    support_headchii->setIconSize(QSize(18, 18));
    support_headchii->setCursor(Qt::PointingHandCursor);
    support_headchii->setFocusPolicy(Qt::NoFocus);
    connect(support_headchii, &QPushButton::clicked, this, [] { OpenHeadchiiDonate(); });
    links->addWidget(support_headchii);
    layout->addLayout(links);
    layout->addSpacing(28);

    auto* hero = new QHBoxLayout;
    hero->setSpacing(36);
    cover = new QLabel;
    cover->setFixedSize(CoverSize, CoverSize);
    hero->addWidget(cover, 0, Qt::AlignTop);

    auto* side = new QVBoxLayout;
    side->setSpacing(0);
    side->addStretch(1);
    title = new QLabel;
    title->setObjectName(QStringLiteral("FritchiiHeroTitle"));
    title->setWordWrap(true);
    title->setMaximumWidth(680);
    side->addWidget(title);
    side->addSpacing(24);
    play = new QPushButton;
    play->setObjectName(QStringLiteral("FritchiiPlay"));
    play->setCursor(Qt::PointingHandCursor);
    play->setIconSize(QSize(18, 18));
    connect(play, &QPushButton::clicked, this, [this] {
        if (hero_path.isEmpty()) {
            hooks.add_folder();
        } else {
            hooks.play(hero_path, hero_id);
        }
    });
    side->addWidget(play, 0, Qt::AlignLeft);
    side->addStretch(1);
    hero->addLayout(side, 1);
    layout->addLayout(hero);

    layout->addSpacing(48);
    row_box = new QWidget;
    row = new QHBoxLayout(row_box);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);
    row->setAlignment(Qt::AlignLeft);
    layout->addWidget(row_box);
    layout->addStretch(1);
    return page;
}

void Home::Refresh() {
    if (Launch::Modern()) {
        if (!page->isHidden()) static_cast<Library*>(page)->Reload();
        return;
    }
    const std::vector<Game> games = CollectGames(hooks.model, window->windowIcon().pixmap(256));

    // The hero: the game picked last, else Ocarina of Time, else the first game.
    const Game* hero = nullptr;
    for (const Game& game : games) {
        if (!hero_path.isEmpty() && game.path == hero_path) {
            hero = &game;
            break;
        }
    }
    if (!hero) {
        for (const Game& game : games) {
            if (game.program_id == OcarinaOfTime) {
                hero = &game;
                break;
            }
        }
    }
    if (!hero && !games.empty()) {
        hero = &games.front();
    }

    if (hero) {
        hero_path = hero->path;
        hero_id = hero->program_id;
        cover->setPixmap(Rounded(hero->icon, CoverSize, 18));
        cover->show();
        title->setText(hero->title);
        play->setText(tr("Play"));
        play->setIcon(Glyph(QStringLiteral("play"), 0x071833, 18));
    } else {
        hero_path.clear();
        hero_id = 0;
        cover->hide();
        title->setText(tr("Add your games"));
        play->setText(tr("Add Folder"));
        play->setIcon(Glyph(QStringLiteral("plus"), 0x071833, 18));
    }

    // The small row: the other games, then "All games" and "Add folder".
    // deleteLater: a tile's own click can land here.
    while (QLayoutItem* item = row->takeAt(0)) {
        if (QWidget* widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    const auto tile = [this](const QIcon& icon, const QString& text) {
        auto* button = new QToolButton(row_box);
        button->setObjectName(QStringLiteral("FritchiiTile"));
        button->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
        button->setIcon(icon);
        button->setIconSize(QSize(TileIcon, TileIcon));
        button->setFixedWidth(TileIcon + 40);
        button->setCursor(Qt::PointingHandCursor);
        button->setFocusPolicy(Qt::NoFocus);
        const QFontMetrics metrics(button->font());
        button->setText(metrics.elidedText(text, Qt::ElideRight, TileIcon + 24));
        button->setToolTip(text);
        row->addWidget(button);
        return button;
    };
    int shown = 0;
    for (const Game& game : games) {
        if (game.path == hero_path || shown == MaxTiles) {
            continue;
        }
        ++shown;
        QToolButton* button = tile(QIcon(Rounded(game.icon, TileIcon, 12)), game.title);
        connect(button, &QToolButton::clicked, this,
                [this, path = game.path, id = game.program_id] {
                    hero_path = path;
                    hero_id = id;
                    Refresh();
                });
    }
    if (!games.empty()) {
        QToolButton* all = tile(Icon(QStringLiteral("list"), 40), tr("All games"));
        all->setIconSize(QSize(40, 40));
        all->setMinimumHeight(TileIcon + 44);
        connect(all, &QToolButton::clicked, this, &Home::ShowList);
    }
    QToolButton* add = tile(Icon(QStringLiteral("plus"), 40), tr("Add folder"));
    add->setIconSize(QSize(40, 40));
    add->setMinimumHeight(TileIcon + 44);
    connect(add, &QToolButton::clicked, this, [this] { hooks.add_folder(); });
}

void Home::ShowHome() {
    list_mode = false;
    game_list->hide();
    placeholder->hide();
    rail->setVisible(!Launch::Modern());
    page->show();
    library_button->setChecked(true);
    Refresh();
}

void Home::ShowList() {
    list_mode = true;
    page->hide();
    rail->show();
    library_button->setChecked(false);
    if (hooks.game_list_empty()) {
        placeholder->show();
    } else {
        game_list->show();
    }
}

void Home::Restore() {
    // A restart shows the list for a moment, and nothing may cover a running game.
    if (hooks.single_window() && hooks.emulation_running()) {
        return;
    }
    if (list_mode) {
        rail->show();
        page->hide();
    } else {
        ShowHome();
    }
}

void Home::OnEmulationStarting() {
    if (!hooks.single_window()) {
        return;
    }
    rail->hide();
    page->hide();
}

bool Home::eventFilter(QObject* watched, QEvent* event) {
    // The main window shows its game list (start up, a game stopped, the list filled): show the
    // home page instead, unless the player asked for the full list.
    if (event->type() == QEvent::Show && (watched == game_list || watched == placeholder)) {
        QTimer::singleShot(0, this, &Home::Restore);
    }
    return QObject::eventFilter(watched, event);
}

} // namespace FritchiiUi
