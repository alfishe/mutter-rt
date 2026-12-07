// mutter-rt: changes to the shell's JS for gnome-shell as mutter-rt's UI
// process. Loaded only there, as a
// mode extension (data/rt-ui-shell/rt-ui-shell-data.py).
//
// Every change ("patch") lists the shell's functions it wraps or relies on:
// each must be there, take the same arguments, and its source must still
// have the steps the patch works with (patterns, not the whole source: other
// changes to it do not matter). When any of that fails, the patch is not
// installed at all and the shell runs as it is: slower, but as designed.
//
// SPDX-License-Identifier: GPL-2.0-or-later

import GLib from 'gi://GLib';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as Overview from 'resource:///org/gnome/shell/ui/overview.js';
import * as OverviewControls from 'resource:///org/gnome/shell/ui/overviewControls.js';
import * as WindowPreview from 'resource:///org/gnome/shell/ui/windowPreview.js';
import * as Workspace from 'resource:///org/gnome/shell/ui/workspace.js';
import * as WorkspaceThumbnail from 'resource:///org/gnome/shell/ui/workspaceThumbnail.js';
import * as WorkspacesView from 'resource:///org/gnome/shell/ui/workspacesView.js';

// null when every [owner, name, arity, patterns] holds (the function is
// there, takes ARITY arguments, its source matches every pattern), else why
// not
export function mismatch(expected) {
    for (const [owner, name, arity, patterns] of expected) {
        const fn = owner?.[name];
        if (typeof fn !== 'function')
            return `${name}: missing`;
        if (fn.length !== arity)
            return `${name}: takes ${fn.length} arguments, not ${arity}`;
        const source = fn.toString();
        const lost = patterns.find(p => !p.test(source));
        if (lost)
            return `${name}: no ${lost}`;
    }
    return null;
}

// The overview's closing tears down the workspaces' views (every window's
// preview, the backgrounds) in its last frame: LayoutManager.hideOverview
// hides overviewGroup, ControlsManager.vfunc_unmap hides the
// WorkspacesDisplay and its vfunc_hide destroys the views: 3-17 ms of the
// tick that completes the animation, so that frame showed late. The views
// are destroyed the same way after that frame is painted, in an idle; the
// next opening destroys what is left before it builds new ones
// (prepareToEnterOverview, before _updateWorkspacesViews).
class DeferOverviewTeardown {
    static env = 'MUTTER_RT_UI_DEFER_OVERVIEW_TEARDOWN';

    constructor() {
        // keepOverviewViews when on: takes the closing's views instead
        this.keeper = null;
        this._pending = [];
        this._paintId = 0;
        this._idleId = 0;
        this._timeoutId = 0;
        // teardowns run, by what ran them: idle, timeout, opening, disable
        this.flushes = {};
    }

    expected() {
        const display = WorkspacesView.WorkspacesDisplay.prototype;
        return [
            // hides the overview's group: what unmaps the controls
            [Object.getPrototypeOf(Main.layoutManager), 'hideOverview', 0,
                [/\boverviewGroup\.hide\(\)/]],
            // the opening builds the views anew
            [display, 'prepareToEnterOverview', 0, [/\b_updateWorkspacesViews\(\)/]],
            // the views it destroys are the ones in _workspacesViews
            [display, 'vfunc_hide', 0,
                [/\b_workspacesViews\b[\s\S]*\.destroy\(\)/, /\b_workspacesViews\s*=\s*\[\]/]],
            [display, '_updateWorkspacesViews', 0,
                [/\b_workspacesViews\b[\s\S]*\.destroy\(\)/, /\b_workspacesViews\.push\(/]],
            // unmapping the controls hides the display
            [OverviewControls.ControlsManager.prototype, 'vfunc_unmap', 0,
                [/\b_workspacesDisplay\??\.hide\(\)/]],
        ];
    }

    _display() {
        const display = Main.overview._overview?.controls?._workspacesDisplay;
        return display instanceof WorkspacesView.WorkspacesDisplay ? display : null;
    }

    check() {
        const display = this._display();
        if (!display)
            return 'no WorkspacesDisplay';
        if (!Array.isArray(display._workspacesViews))
            return 'no WorkspacesDisplay._workspacesViews';
        return mismatch(this.expected());
    }

    get pending() {
        return this._pending.length;
    }

    enable() {
        const patch = this;
        const layout = Object.getPrototypeOf(Main.layoutManager);
        const display = WorkspacesView.WorkspacesDisplay.prototype;

        this._layout = layout;
        this._hideOverview = layout.hideOverview;
        this._prepareToEnterOverview = display.prepareToEnterOverview;

        const hideOverview = this._hideOverview;
        layout.hideOverview = function () {
            const wd = patch._display();
            const views = wd?._workspacesViews ?? [];
            if (wd)
                wd._workspacesViews = [];
            try {
                return hideOverview.call(this);
            } finally {
                if (wd && wd.visible && wd._workspacesViews.length === 0) {
                    // not hidden: its views stay as they were
                    wd._workspacesViews = views;
                } else if (views.length > 0 && !patch.keeper?.keep(views)) {
                    patch._pending.push(...views);
                    patch._schedule();
                }
            }
        };

        const prepareToEnterOverview = this._prepareToEnterOverview;
        display.prepareToEnterOverview = function () {
            patch.flush('opening');
            if (!patch.keeper?.reuse(this))
                return prepareToEnterOverview.call(this);
            // the kept views are this opening's: everything else as stock
            this._updateWorkspacesViews = () => {};
            try {
                return prepareToEnterOverview.call(this);
            } finally {
                delete this._updateWorkspacesViews;
            }
        };
    }

    disable() {
        this.flush('disable');
        this._layout.hideOverview = this._hideOverview;
        WorkspacesView.WorkspacesDisplay.prototype.prepareToEnterOverview =
            this._prepareToEnterOverview;
    }

    // after the next paint of the stage, when the main loop is idle; 1 s at
    // the latest
    _schedule() {
        if (this._paintId || this._idleId)
            return;
        this._paintId = global.stage.connect('after-paint', () => {
            global.stage.disconnect(this._paintId);
            this._paintId = 0;
            this._idleId = GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
                this._idleId = 0;
                this.flush('idle');
                return GLib.SOURCE_REMOVE;
            });
        });
        this._timeoutId = GLib.timeout_add(GLib.PRIORITY_DEFAULT_IDLE, 1000, () => {
            this._timeoutId = 0;
            this.flush('timeout');
            return GLib.SOURCE_REMOVE;
        });
    }

    // destroys VIEWS with the pending ones, after the next paint
    discard(views) {
        if (views.length === 0)
            return;
        this._pending.push(...views);
        this._schedule();
    }

    flush(by) {
        if (this._pending.length > 0)
            this.flushes[by] = (this.flushes[by] ?? 0) + 1;
        if (this._paintId) {
            global.stage.disconnect(this._paintId);
            this._paintId = 0;
        }
        for (const id of [this._idleId, this._timeoutId]) {
            if (id)
                GLib.source_remove(id);
        }
        this._idleId = this._timeoutId = 0;
        // as vfunc_hide does, in its order
        const views = this._pending;
        this._pending = [];
        for (const view of views)
            view.destroy();
    }
}

// Every opening built the workspaces' views anew (_updateWorkspacesViews:
// a preview per window, the backgrounds, the secondary monitors' displays):
// 12-21 ms of JS at 4K before the opening's first frame. The closing's views
// are kept instead (hidden with the overview; they follow the windows and
// workspaces on their own, as they do while it is open) and the next opening
// takes them when they are what a new build would make: the same monitors
// and settings, a WorkspacesView or SecondaryMonitorDisplay per monitor, the
// workspaces in order, every workspace with a preview for exactly the
// windows a new one would take. Then: the stacking synced, overlays hidden,
// previews' opacity as new ones get it, the primary view's visibility as
// the display has it. Anything else: they
// are destroyed and built anew as stock does. A change of monitors destroys
// them at once. Works through deferOverviewTeardown (its hideOverview takes
// the closing's views).
class KeepOverviewViews {
    static env = 'MUTTER_RT_UI_KEEP_OVERVIEW_VIEWS';

    constructor(ext) {
        this._ext = ext;
        this._kept = null;
        this._key = null;
        // false: the closing's views go to the teardown (tests)
        this.active = true;
        this.reuses = 0;
        // openings that built anew though views were kept, by why
        this.misses = {};
    }

    expected() {
        const display = WorkspacesView.WorkspacesDisplay.prototype;
        const workspace = Workspace.Workspace.prototype;
        return [
            // the opening builds the views through this method (the shell's
            // function: deferOverviewTeardown wraps it)
            [{prepareToEnterOverview: this._defer()._prepareToEnterOverview},
                'prepareToEnterOverview', 0, [/\bthis\._updateWorkspacesViews\(\)/]],
            // what a build makes: a view per monitor, the primary one's
            // visibility from the display
            [display, '_updateWorkspacesViews', 0, [
                /\bnew WorkspacesView\(/, /\bnew SecondaryMonitorDisplay\(/,
                /\b_primaryIndex\s*=\s*Main\.layoutManager\.primaryIndex/,
                /\.visible\s*=\s*this\._primaryVisible/]],
            [WorkspacesView.WorkspacesView.prototype, 'syncStacking', 1, []],
            [WorkspacesView.SecondaryMonitorDisplay.prototype, 'syncStacking', 1, []],
            // which windows a workspace takes
            [workspace, '_init', 3, [/\b_isMyWindow\b/, /\b_isOverviewWindow\(/]],
            [workspace, '_isMyWindow', 1, []],
            [workspace, '_isOverviewWindow', 1, []],
            [WindowPreview.WindowPreview.prototype, 'hideOverlay', 1, []],
            // a preview's opacity as a new one gets it (sets it only for
            // windows not showing: a kept one stays transparent once its
            // window is unminimized)
            [Workspace.WorkspaceLayout.prototype, '_syncOpacity', 2, [/\.opacity\s*=/]],
        ];
    }

    _defer() {
        return this._ext.patch('deferOverviewTeardown');
    }

    check() {
        if (!this._defer())
            return 'deferOverviewTeardown not on';
        return mismatch(this.expected());
    }

    get kept() {
        return this._kept?.length ?? 0;
    }

    enable() {
        this._defer().keeper = this;
        Main.layoutManager.connectObject('monitors-changed', () => this.drop(), this);
    }

    disable() {
        Main.layoutManager.disconnectObject(this);
        const defer = this._defer();
        if (defer?.keeper === this)
            defer.keeper = null;
        this.drop();
    }

    // the closing's views: true when kept
    keep(views) {
        if (!this.active)
            return false;
        this.drop();
        this._kept = views;
        this._key = this._config();
        return true;
    }

    // the kept views to the teardown
    drop() {
        const views = this._kept ?? [];
        this._kept = null;
        this._defer()?.discard(views);
    }

    // what decides which views a build makes, besides the windows
    _config() {
        const layout = Main.layoutManager;
        const settings = Main.overview._overview?.controls?._workspacesDisplay?._settings;
        return JSON.stringify([
            layout.primaryIndex,
            layout.monitors.map(m => [m.x, m.y, m.width, m.height, m.geometry_scale]),
            settings?.get_boolean('workspaces-only-on-primary'),
        ]);
    }

    static workspaces(view) {
        const inner = view instanceof WorkspacesView.SecondaryMonitorDisplay
            ? view._workspacesView : view;
        return inner?._workspaces ?? (inner?._workspace ? [inner._workspace] : null);
    }

    // null when VIEWS are what a build would make now, else why not
    _differs(views) {
        if (this._config() !== this._key)
            return 'config';
        const {primaryIndex, monitors} = Main.layoutManager;
        if (views.length !== monitors.length)
            return 'monitors';
        const all = global.get_window_actors().map(a => a.meta_window);
        for (let i = 0; i < views.length; i++) {
            const view = views[i];
            const Want = i === primaryIndex
                ? WorkspacesView.WorkspacesView : WorkspacesView.SecondaryMonitorDisplay;
            if (!(view instanceof Want) || !view.get_parent())
                return 'view';
            const workspaces = KeepOverviewViews.workspaces(view);
            if (!workspaces)
                return 'workspaces';
            if (workspaces.length > 1 || workspaces[0]?.metaWorkspace) {
                const manager = global.workspace_manager;
                if (workspaces.length !== manager.n_workspaces ||
                    workspaces.some((ws, j) =>
                        ws.metaWorkspace !== manager.get_workspace_by_index(j)))
                    return 'workspaces';
            }
            for (const ws of workspaces) {
                if (!(ws instanceof Workspace.Workspace) || ws.monitorIndex !== i)
                    return 'workspaces';
                const want = all.filter(w => ws._isMyWindow(w) && ws._isOverviewWindow(w));
                const have = ws._windows.map(p => p.metaWindow);
                if (have.length !== want.length || new Set(have).size !== have.length ||
                    want.some(w => !have.includes(w)))
                    return 'windows';
            }
        }
        return null;
    }

    // the kept views into DISPLAY for its opening: true when taken
    reuse(display) {
        const views = this._kept;
        if (!views)
            return false;
        this._kept = null;
        let why;
        try {
            why = this._differs(views);
        } catch (e) {
            why = `${e}`;
        }
        if (why) {
            this.misses[why] = (this.misses[why] ?? 0) + 1;
            // as _updateWorkspacesViews would, before its build
            for (const view of views)
                view.destroy();
            return false;
        }
        display._primaryIndex = Main.layoutManager.primaryIndex;
        display._workspacesViews = views;
        views[display._primaryIndex].visible = display._primaryVisible;
        const stack = stackIndices();
        for (const view of views) {
            view.syncStacking(stack);
            for (const ws of KeepOverviewViews.workspaces(view)) {
                const layout = ws._container.layout_manager;
                for (const preview of ws._windows) {
                    preview.hideOverlay(false);
                    preview.opacity = 255;
                    layout._syncOpacity(preview, preview.metaWindow);
                }
            }
        }
        this.reuses++;
        return true;
    }
}

// the stacking as the overview's windows-restacked has it
function stackIndices() {
    const stack = {};
    global.get_window_actors().forEach((a, i) => {
        stack[a.meta_window.get_stable_sequence()] = i;
    });
    return stack;
}

// Every ThumbnailsBox (the workspace thumbnails: the controls' and each
// secondary monitor's) destroyed its thumbnails on the overview's 'hidden'
// (1.5-3.6 ms at 4K, in the closing's last tick) and built them on
// 'showing' (6.6-8.8 ms before the opening's first frame). On 'hidden' the
// thumbnails are kept instead: out of the box's list (as destroyed for the
// box), its workspace signals disconnected as stock does; each thumbnail
// follows its windows on its own. On 'showing' the box takes them back when
// they are what a build would make: the same monitor and porthole, a
// thumbnail per workspace in order, each at rest (NORMAL), with a clone for
// exactly the windows a new one would take; the rest of _createThumbnails
// runs as stock, its addThumbnails taking the kept thumbnails the way it
// adds new ones on the first fill; then the stacking is synced. Anything
// else: they are destroyed and built anew. A change of monitors destroys
// them at once.
class KeepThumbnails {
    static env = 'MUTTER_RT_UI_KEEP_THUMBNAILS';

    constructor() {
        this._boxes = new Set();
        this._inHidden = false;
        // false: destroyed on 'hidden' as stock (tests)
        this.active = true;
        this.reuses = 0;
        // fills that built anew though thumbnails were kept, by why
        this.misses = {};
    }

    expected() {
        const box = WorkspaceThumbnail.ThumbnailsBox.prototype;
        const thumbnail = WorkspaceThumbnail.WorkspaceThumbnail.prototype;
        return [
            // 'hidden' destroys the thumbnails, 'showing' builds them
            [box, '_init', 2, [/'showing',\s*\(\)\s*=>\s*this\._createThumbnails\(\)/,
                /'hidden',\s*\(\)\s*=>\s*this\._destroyThumbnails\(\)/]],
            [Object.getPrototypeOf(Main.overview), '_changeShownState', 1, [/\bthis\.emit\(/]],
            [box, '_createThumbnails', 0, [/\bthis\._thumbnails\.length\s*>\s*0\)\s*return/,
                /\bthis\.addThumbnails\(0,\s*workspaceManager\.n_workspaces\)/]],
            [box, '_destroyThumbnails', 0, [/\b_transientSignalHolder\.destroy\(\)/,
                /\bdelete this\._transientSignalHolder\b/, /\b_thumbnails\s*=\s*\[\]/]],
            // the first fill, which _addKept does with the kept thumbnails
            [box, 'addThumbnails', 2, [/\bnew WorkspaceThumbnail\(/, /\.setPorthole\(/,
                /\b_thumbnails\.push\(/, /\bthumbnail\.state\s*=\s*ThumbnailState\.NORMAL/,
                /\b_stateCounts\[thumbnail\.state\]\+\+/, /\b_queueUpdateStates\(\)/,
                /\bset_child_above_sibling\(this\._indicator,\s*null\)/, /\b_spliceIndex\s*=\s*-1/]],
            [box, '_queueUpdateStates', 0, []],
            [box, '_syncStacking', 2, []],
            // which windows a thumbnail takes
            [thumbnail, '_init', 2, [/\blocated_on_workspace\(/, /\b_isMyWindow\(/,
                /\b_isOverviewWindow\(/]],
            [thumbnail, '_isMyWindow', 1, []],
            [thumbnail, '_isOverviewWindow', 1, []],
            [thumbnail, 'setPorthole', 4, []],
        ];
    }

    check() {
        if (typeof Main.overview.emit !== 'function')
            return 'no Main.overview.emit';
        if (WorkspaceThumbnail.ThumbnailState?.NORMAL === undefined)
            return 'no ThumbnailState.NORMAL';
        return mismatch(this.expected());
    }

    get kept() {
        return [...this._boxes].reduce((n, box) => n + box._rtKeptThumbnails.thumbnails.length, 0);
    }

    enable() {
        const patch = this;
        const box = WorkspaceThumbnail.ThumbnailsBox.prototype;
        this._createThumbnails = box._createThumbnails;
        this._destroyThumbnails = box._destroyThumbnails;

        const destroy = this._destroyThumbnails;
        box._destroyThumbnails = function () {
            if (patch._inHidden && patch.active && this._thumbnails.length > 0 &&
                !this._rtKeptThumbnails) {
                patch._keep(this);
                return undefined;
            }
            return destroy.call(this);
        };

        const create = this._createThumbnails;
        box._createThumbnails = function () {
            const kept = this._thumbnails.length === 0 ? patch._take(this) : null;
            if (!kept)
                return create.call(this);
            this.addThumbnails = (start, count) => patch._addKept(this, kept, start, count);
            try {
                return create.call(this);
            } finally {
                delete this.addThumbnails;
                this._syncStacking(Main.overview, stackIndices());
                patch.reuses++;
            }
        };

        // the overview's own emit: 'hidden' runs the boxes' teardowns
        const emit = Main.overview.emit;
        this._ownEmit = Object.hasOwn(Main.overview, 'emit') ? emit : null;
        Main.overview.emit = function (name, ...args) {
            if (name !== 'hidden')
                return emit.call(this, name, ...args);
            patch._inHidden = true;
            try {
                return emit.call(this, name, ...args);
            } finally {
                patch._inHidden = false;
            }
        };
        Main.layoutManager.connectObject('monitors-changed', () => this.drop(), this);
    }

    disable() {
        Main.layoutManager.disconnectObject(this);
        if (this._ownEmit)
            Main.overview.emit = this._ownEmit;
        else
            delete Main.overview.emit;
        const box = WorkspaceThumbnail.ThumbnailsBox.prototype;
        box._createThumbnails = this._createThumbnails;
        box._destroyThumbnails = this._destroyThumbnails;
        this.drop();
    }

    _key(box) {
        const p = box._porthole;
        return JSON.stringify([box._monitorIndex, p && [p.x, p.y, p.width, p.height]]);
    }

    // as _destroyThumbnails, but the thumbnails kept
    _keep(box) {
        box._transientSignalHolder.destroy();
        delete box._transientSignalHolder;
        box._rtKeptThumbnails = {thumbnails: box._thumbnails, key: this._key(box)};
        box._thumbnails = [];
        this._boxes.add(box);
        box.connectObject('destroy', () => this._boxes.delete(box), this);
    }

    // destroys every kept thumbnail
    drop() {
        for (const box of this._boxes) {
            box.disconnectObject(this);
            const {thumbnails} = box._rtKeptThumbnails;
            delete box._rtKeptThumbnails;
            for (const thumbnail of thumbnails)
                thumbnail.destroy();
        }
        this._boxes.clear();
    }

    // BOX's kept thumbnails when a build would make them, else null (and
    // they are destroyed)
    _take(box) {
        const kept = box._rtKeptThumbnails;
        if (!kept)
            return null;
        delete box._rtKeptThumbnails;
        box.disconnectObject(this);
        this._boxes.delete(box);
        let why;
        try {
            why = this._differs(box, kept);
        } catch (e) {
            why = `${e}`;
        }
        if (!why)
            return kept.thumbnails;
        this.misses[why] = (this.misses[why] ?? 0) + 1;
        for (const thumbnail of kept.thumbnails)
            thumbnail.destroy();
        return null;
    }

    _differs(box, kept) {
        if (this._key(box) !== kept.key)
            return 'config';
        const manager = global.workspace_manager;
        const {thumbnails} = kept;
        if (thumbnails.length !== manager.n_workspaces)
            return 'workspaces';
        const actors = global.get_window_actors();
        for (let i = 0; i < thumbnails.length; i++) {
            const t = thumbnails[i];
            if (!(t instanceof WorkspaceThumbnail.WorkspaceThumbnail) || t.get_parent() !== box ||
                t._removed || t.state !== WorkspaceThumbnail.ThumbnailState.NORMAL ||
                t.metaWorkspace !== manager.get_workspace_by_index(i))
                return 'workspaces';
            const want = actors.filter(a => a.meta_window.located_on_workspace(t.metaWorkspace) &&
                t._isMyWindow(a) && t._isOverviewWindow(a)).map(a => a.meta_window);
            const have = t._windows.map(c => c.metaWindow);
            if (have.length !== want.length || new Set(have).size !== have.length ||
                want.some(w => !have.includes(w)))
                return 'windows';
        }
        return null;
    }

    // addThumbnails' first fill, with the kept thumbnails for new ones
    _addKept(box, kept, start, count) {
        const p = box._porthole;
        for (let k = start; k < start + count; k++) {
            const thumbnail = kept[k];
            thumbnail.setPorthole(p.x, p.y, p.width, p.height);
            box._thumbnails.push(thumbnail);
            thumbnail.state = WorkspaceThumbnail.ThumbnailState.NORMAL;
            box._stateCounts[thumbnail.state]++;
        }
        box._queueUpdateStates();
        box.set_child_above_sibling(box._indicator, null);
        box._spliceIndex = -1;
    }
}

// The closing's end ran in the tick that completes its animation: the
// timeline's onStopped calls Overview._hideDone, which hides the overview's
// group (LayoutManager.hideOverview), emits 'hidden' and drops the panel's
// overview style: 5-7 ms of JS at 4K, then that frame repaints both of the
// UI's layers (the desktop back under the windows, 4-8 ms), 10-16 ms in one
// frame against about 3, and it reached the core a refresh late (mutter-rt
// on the real unreal-rdp pipeline, 4K, 60 Hz: in about every other closing,
// the closing's last frame shown twice). _hideDone now runs after the
// stage's next paint, from a default-priority idle (before the next frame's
// dispatch, in the time between frames; 100 ms at the latest), so the next
// frame only paints. That paint shows the animation's end, where the
// overview's windows are where the windows are: the frame stock never
// showed. Meanwhile the overview is still animating as far as the shell is
// concerned (_animationInProgress): show() and hide() behave as they do
// during the animation, and _hideDone handles a show() as stock does.
class DeferHideDone {
    static env = 'MUTTER_RT_UI_DEFER_HIDE_DONE';

    constructor() {
        this._paintId = 0;
        this._idleId = 0;
        this._timeoutId = 0;
        this._pending = null;
        // _hideDone runs, by what ran them: idle, timeout, disable
        this.runs = {};
    }

    expected() {
        const proto = Overview.Overview.prototype;
        return [
            // the closing's end: hides the overview and emits 'hidden'
            [proto, '_hideDone', 0,
                [/\bhideOverview\(\)/, /\b_changeShownState\(/, /\b_animationInProgress\s*=\s*false/]],
            // called through the instance at the animation's end (so the
            // prototype's is the one called)
            [proto, '_animateNotVisible', 0, [/\bthis\._hideDone\(\)/]],
        ];
    }

    check() {
        if (!(Main.overview instanceof Overview.Overview))
            return 'Main.overview is no Overview';
        return mismatch(this.expected());
    }

    enable() {
        const patch = this;
        const proto = Overview.Overview.prototype;
        this._hideDone = proto._hideDone;
        proto._hideDone = function () {
            if (patch._pending)
                patch.run('again');
            patch._pending = () => patch._hideDone.call(this);
            patch._schedule();
        };
    }

    disable() {
        this.run('disable');
        Overview.Overview.prototype._hideDone = this._hideDone;
    }

    get pending() {
        return this._pending !== null;
    }

    _schedule() {
        this._paintId = global.stage.connect('after-paint', () => {
            global.stage.disconnect(this._paintId);
            this._paintId = 0;
            this._idleId = GLib.idle_add(GLib.PRIORITY_DEFAULT, () => {
                this._idleId = 0;
                this.run('idle');
                return GLib.SOURCE_REMOVE;
            });
        });
        this._timeoutId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 100, () => {
            this._timeoutId = 0;
            this.run('timeout');
            return GLib.SOURCE_REMOVE;
        });
    }

    run(by) {
        if (this._paintId) {
            global.stage.disconnect(this._paintId);
            this._paintId = 0;
        }
        for (const id of [this._idleId, this._timeoutId]) {
            if (id)
                GLib.source_remove(id);
        }
        this._idleId = this._timeoutId = 0;
        const pending = this._pending;
        this._pending = null;
        if (!pending)
            return;
        this.runs[by] = (this.runs[by] ?? 0) + 1;
        pending();
    }
}

const PATCHES = {
    deferHideDone: DeferHideDone,
    deferOverviewTeardown: DeferOverviewTeardown,
    keepOverviewViews: KeepOverviewViews,
    keepThumbnails: KeepThumbnails,
};

export default class MutterRtUiExtension extends Extension {
    enable() {
        // name -> 'on', 'off (env)' or 'skipped: why'
        this.patches = {};
        this._on = {};
        for (const [name, Patch] of Object.entries(PATCHES)) {
            if (GLib.getenv(Patch.env) === '0') {
                this.patches[name] = 'off (env)';
                continue;
            }
            const patch = new Patch(this);
            let why;
            try {
                why = patch.check();
            } catch (e) {
                why = `check failed: ${e}`;
            }
            if (why) {
                this.patches[name] = `skipped: ${why}`;
                console.warn(`mutter-rt-ui: ${name} not installed: ${why}`);
                continue;
            }
            patch.enable();
            this._on[name] = patch;
            this.patches[name] = 'on';
        }
    }

    disable() {
        for (const patch of Object.values(this._on ?? {}).reverse())
            patch.disable();
        this._on = {};
        this.patches = {};
    }

    patch(name) {
        return this._on?.[name] ?? null;
    }
}
