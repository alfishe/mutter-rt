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
import * as OverviewControls from 'resource:///org/gnome/shell/ui/overviewControls.js';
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
                } else if (views.length > 0) {
                    patch._pending.push(...views);
                    patch._schedule();
                }
            }
        };

        const prepareToEnterOverview = this._prepareToEnterOverview;
        display.prepareToEnterOverview = function () {
            patch.flush('opening');
            return prepareToEnterOverview.call(this);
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

const PATCHES = {deferOverviewTeardown: DeferOverviewTeardown};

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
            const patch = new Patch();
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
        for (const patch of Object.values(this._on ?? {}))
            patch.disable();
        this._on = {};
        this.patches = {};
    }

    patch(name) {
        return this._on?.[name] ?? null;
    }
}
