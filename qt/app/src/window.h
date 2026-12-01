#pragma once
class QFileDialog;
#include "duplicates.h"
#include "gallery.h"
#include "overlays.h"
#include "panels.h"
#include "root_watcher.h"
#include "security.h"
#include "sidebar.h"
#include "updater.h"
#include "viewer.h"
#include <QMainWindow>
#include <array>
#include <QSet>
#include <QStackedWidget>
class HashPill;
struct ImportPlan;
struct UiState {
  int columns = 7;
  double sidebarFraction = 0.2;  // Default 20% of the width, 16% to 24%.
  QString sortKey = QStringLiteral("name"), sortDir = QStringLiteral("asc"), rootDir, decoyRoot, language = QStringLiteral("en"), layout = QStringLiteral("default");
  bool contentProtected = false, scroll60 = false, autoUpdate = true;
};
class MainWindow : public QMainWindow {
  Q_OBJECT
public:
  MainWindow(const QString &profile, const QString &root, const QString &legacyProfile);
  ~MainWindow() override;
  CoreClient *core() { return &core_; }
  GalleryModel *model() { return &model_; }
  GalleryView *gallery() { return gallery_; }
  DuplicatesView *duplicates() { return duplicates_; }
  Viewer *viewer() { return viewer_; }
  AlbumTree *tree() { return tree_; }
  ThumbPipeline *pipeline() { return &pipeline_; }
  ToastHost *toasts() { return toasts_; }
  Updater *updater() { return updater_; }
  QWidget *overlayHost() { return host_; }
  bool coreReady() const { return coreReady_; }
  bool albumsReady() const { return albumsReady_; }
  int hashDone() const { return hashDone_; }
  int hashTotal() const { return hashTotal_; }
  qint64 processed() const { return processed_; }
  // album: reopened when the root still has it, instead of the first one.
  bool openRoot(const QString &root, QString album = {});
  void activateAlbum(const QString &id, std::function<void()> done = {});
  void openViewer(int index);
  void stepViewer(int delta);
  int viewerIndex() const { return viewerIndex_; }
  void showDuplicates(bool show, std::function<void()> done = {});
  bool duplicatesVisible() const { return stack_->currentWidget() == duplicates_; }
  // Mutations return through done(error).
  void moveItems(const QVector<MediaItem> &items, const QString &targetId, std::function<void(QString)> done = {});
  void deleteItems(const QVector<MediaItem> &items, std::function<void(QString)> done = {});
  void importPaths(const QStringList &paths, const QString &albumId, std::function<void(QString)> done = {});
  // The files of a planned import, by album folder relative to the target album.
  void runImport(const ImportPlan &plan, const QString &albumId, std::function<void(QString)> done);
  void refresh(std::function<void()> done = {});
  void moveAlbum(const QString &albumId, const QString &parentId, std::function<void(QString)> done = {});
  void renameAlbum(const QString &albumId, const QString &name, std::function<void(QString)> done = {});
  void deleteAlbum(const QString &albumId, std::function<void(QString)> done = {});
  void createAlbum(const QString &parentPath, const QString &name, std::function<void()> done = {});
  // Scope of the inventory scan after the last createAlbum: "album:<id>" or "library" (QA readback).
  const QString &lastAlbumScan() const { return lastAlbumScan_; }
  void openSettings();
  void openAdvancedSettings();
  void setLayoutKind(const QString &layout);
  void setSort(const QString &key);
  void setSortDirection(const QString &direction);
  void setLocked(bool locked);
  bool locked() const { return locked_; }
  bool shielded() const { return unfocused_; }
  bool displayDecoy() const { return displayDecoy_; }
  bool lockscreenEnabled() const { return lockscreenEnabled_; }
  bool privacyEnabled() const { return privacyEnabled_; }
  bool hardeningEnabled() const { return hardening_; }
  // The open root is encrypted and unlocked: screenshots are blocked and files leave only decrypted, on request.
  bool inProtectedRoot() const { return !vaultRoot_.isEmpty() && !displayDecoy_; }
  // Locking returns to an unlock screen instead of showing the lock screen: an encrypted root, or the decoy gallery
  // opened with the decoy password from one.
  bool vaultLockable() const { return inProtectedRoot() || (displayDecoy_ && !decoyVault_.isEmpty()); }
  VaultUnlock *vaultScreen() { return vaultScreen_; }
  PreloadOverlay *processingScreen() { return preload_; }
  void setFavorite(const MediaItem &item, bool favorite, std::function<void(QString)> done = {});
  void setItemsDate(const QVector<MediaItem> &items, qint64 timestamp, std::function<void(QString)> done = {});
  void copyItems(const QVector<MediaItem> &items);
  void pasteFromClipboard();
  void applyLanguage(const QString &language);
  void resetRoot();
  void setDebuggerVisible(bool visible);
  QString profile() const { return profile_; }
  const UiState &ui() const { return ui_; }
#ifdef ROOM237_QA
  void setUnfocusedForQa(bool unfocused) { setUnfocused(unfocused); }
  void applySettingsForQa(const QJsonObject &settings) { onSettings(settings); }
  void setColumnsForQa(int columns) { columnsSlider_->setValue(columns, true); }
#endif
signals:
  void coreBecameReady();
  void healthy();
protected:
  void resizeEvent(QResizeEvent *event) override;
  void moveEvent(QMoveEvent *event) override;
  void closeEvent(QCloseEvent *event) override;
  void changeEvent(QEvent *event) override;
  bool eventFilter(QObject *object, QEvent *event) override;
  void mousePressEvent(QMouseEvent *event) override;
  void mouseDoubleClickEvent(QMouseEvent *event) override;
private:
  // Whether a press at `pos` (window coordinates) is on the title bar rather than on a control.
  bool titleDragAt(const QPoint &pos) const;
  bool handleTitlePress(QMouseEvent *event);
  quint64 titlePressStamp_ = 0;
#ifdef ROOM237_QA
  friend class QaDriver;
  QFileDialog *qaRootDialog_ = nullptr;
#endif
  bool rootAllowed(const QString &root) const;
  QString rootDialogStart(bool decoy = false) const;
  // qaStart: the folder a QA run opens the native dialog at; ignored outside QA builds.
  void pickRootDirectory(const QString &kind, const QString &qaStart = {});
  void followRenamedAlbum(const QString &from, const QString &to, const QString &error, std::function<void(QString)> done);
  void acceptChosenRoot(const QString &kind, const QString &path, std::function<void(QString)> done = {});
  bool switchDecoy();
  bool clearDecoy();
  bool uiRootsRefused_ = false;
  void buildContent();
  void buildActions();
  SettingsCallbacks settingsCallbacks();
  void onEvent(const QString &name, const QJsonValue &payload);
  void rebuildTree();
  // The open album can be renamed, moved or removed behind the application's back.
  void followActiveAlbum();
  void refreshFavoriteCounts();
  void showMediaMenu(int index, QPoint global);
  void showAlbumMenu(const QString &albumId, QPoint global);
  void updateHeader();
  void updateStatus();
  void updateHashing();
  void onSettings(const QJsonObject &settings);
  void enterGallery();
  void showStartScreens();
  void showMissingRoot(const QString root);
  void updateDirectoryTexts();
  void updatePrivacySurface();
  QJsonObject vaultStatus(const QString &root) const;
  void showVaultUnlock(const QString &root);
  void onVaultUnlocked(bool decoy);
  void lockVault();
  void offerEncryption();
  void startHardeningSetup();
  void removeEncryption();
  void resumeEncryption();
  void replaceFactor();
  void onVaultProgress(const QJsonObject &progress);
  // The open root is left or locked: its pass reports no more, so its screen and toasts stop waiting for it.
  void dropVaultPass();
  // A toast that waits for the pass sealing added files: its final kind and text, and the report number after which
  // the files are sealed.
  struct SealToast {
    int id;
    ToastHost::Kind kind;
    QString text;
    int after;
  };
  // The toast of an import into the open encrypted root: busy until the pass sealing its files reports.
  void awaitSeal(int toast, int added, ToastHost::Kind kind, const QString &text, int after);
  void settleSeal(const SealToast &seal, const QString &phase);
  // The toast of encrypting or decrypting the whole root, settled by the first report numbered after `after`.
  void showVaultToast(const QString &text, int after);
  void settleVaultToast(const QString &phase, const QString &error);
  // Closes the open library: locks an encrypted root, drops its previews and copies, stops an import.
  void closeRoom();
  bool setupOpen() const;
  void updateToastPrivacy();
  // While a pass converts the files of the open root, moves and deletions wait: a toast says so and `done` gets
  // kVaultBusy. False when nothing runs.
  bool refuseDuringVaultPass(const std::function<void(QString)> &done);
  // The inactivity lock, deferred while files of the open root are being encrypted or decrypted.
  void lockWhenIdle();
  void setProcessing(bool processing);
  // Decrypted copies of `items` for another app, after the user agreed in this unlock.
  void confirmExport(std::function<void()> proceed);
  std::optional<QList<QUrl>> exportUrls(const QVector<MediaItem> &items);
  void applyExportGate();
  void setUnfocused(bool unfocused);
  void scheduleReconcile(const QString &directory);
  void reconcileNow();
  void afterMutation(const QStringList &albums, std::function<void()> done);
  void updateWatcher();
  void probeDuplicates();
  void loadUiState();
  void saveUiState();
  void onViewerClosed();
  // The direction of the last step in the viewer: 1 forward, -1 back.
  int viewerStep_ = 1;
  // The window as it looks under the viewer, for the close animation.
  QPixmap grabBehindViewer();
  void selectedOrItem(const MediaItem &item, bool useSelection, std::function<void(QVector<MediaItem>)> done);
  bool galleryKeysAllowed() const;
  void showToast(int kind, const QString &text);
  void resolveNeighbors();
  void refreshTexts();
  QString lastAlbumScan_;
  QString effectiveRoot() const { return displayDecoy_ && !ui_.decoyRoot.isEmpty() ? ui_.decoyRoot : ui_.rootDir; }
  CoreClient core_;
  GalleryModel model_;
  ThumbPipeline pipeline_;
  QWidget *host_, *sidebarPanel_, *sidebar_, *header_, *rightPane_, *sidebarHandle_;
  GalleryView *gallery_;
  DuplicatesView *duplicates_;
  Viewer *viewer_;
  AlbumTree *tree_;
  QStackedWidget *stack_;
  Segmented *layoutControl_;
  TextButton *sortButton_, *dupButton_;
  IconButton *directionButton_, *favoritesButton_, *albumMenuButton_, *keyboardButton_, *settingsButton_;
  NumberSlider *columnsSlider_;
  HashPill *hashPill_;
  ToastHost *toasts_;
  StartupScreen *startupScreen_;
  HeroScreen *directoryScreen_, *confirmScreen_, *lockScreen_;
  TextButton *retryRoot_, *chooseRoot_, *confirmOpen_, *pickAnother_;
  QString missingRoot_;  // Library folder that was not found; empty when the start screen asks for a new one.
  QVariantAnimation lockFade_, workspaceFade_, gearSpin_;
  QWidget *debugger_ = nullptr;
  LoggerPanel *logger_ = nullptr;
  quint64 lastKeyStamp_ = 0;
  int lastKey_ = 0;
  PrivacyShield *shield_;
  VaultUnlock *vaultScreen_;
  QTimer workersSave_;
  std::array<int, 3> preloadWorkers_{4, 4, 4};  // Preview, metadata and encryption threads.
  QList<QPointer<QAction>> disabledActions_;
  QString vaultRoot_;  // The open root when it is encrypted and unlocked.
  QString decoyVault_;  // The encrypted root whose unlock screen opened the decoy gallery now shown.
  QSet<QString> offeredRoots_;
  QTimer vaultRefresh_;
  bool vaultPass_ = false;  // Files of the open root are being encrypted or decrypted.
  int vaultToast_ = 0;      // The toast of encrypting or decrypting the whole root, until the pass ends.
  // Toasts of imports into the open encrypted root that wait for the pass encrypting their files: id and final text.
  QList<SealToast> sealToasts_;
  int vaultToastAfter_ = -1;
  // The last report of a pass of the open root: its number, phase and error (vault_ops::encrypt).
  int vaultReport_ = 0;
  QString vaultPhase_, vaultError_;
  QString vaultPhaseRunning_;  // "encrypting" or "decrypting" while vaultPass_.
  // Grows when the open library closes, locks or changes: work started for the old one stops.
  quint64 rootEpoch_ = 0;
  bool hardening_ = false, exportAllowed_ = false;
  PreloadOverlay *preload_;
  QLabel *dragHint_;
  Updater *updater_;
  RootWatcher watcher_;
  QTimer reconcileTimer_, thumbRefresh_, inactivity_, saveTimer_, windowStateTimer_, coverRefresh_, duplicateProbe_;
  QString profile_, cliRoot_, keyBuffer_;
  QElapsedTimer keyClock_;
  UiState ui_;
  bool coreReady_ = false, albumsReady_ = false, allowOpen_ = false, settingsLoaded_ = false, preloadRunning_ = false;
  bool privacyEnabled_ = false, lockscreenEnabled_ = false, confirmOpenEnabled_ = false, locked_ = false, unfocused_ = false, displayDecoy_ = false;
  bool reconcileRoot_ = false, healthyMarked_ = false, closing_ = false, resizingSidebar_ = false, batchRunning_ = false;
  QSet<QString> reconcileAlbums_;
  // Albums the app itself is changing: their folder events wait for the reconcile at the end of the operation.
  QHash<QString, int> busyAlbums_;
  void markBusy(const QStringList &albums, int delta);
  QHash<QString, qint64> lastReconcile_;
  QString activeDirectoryId_;
  int activeMissingAfter_ = -1;  // Listing number at the first miss of the open album; -1 when it was found.
  QStringList knownAlbumIds_;
  QElapsedTimer reconcileClock_;
  int hashDone_ = 0, hashTotal_ = 0, viewerIndex_ = -1, updateToast_ = 0;
  qint64 processed_ = 0;
  QHash<QString, int> favoriteCounts_;
  QVector<MediaItem> previewItems_;
  int previewGroup_ = 0;
  QVariantAnimation startFade_;
};
