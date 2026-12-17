(function() {
    const switchViewport = 'width=1280, user-scalable=no';
    const footerActions = {};

    window.nxemuPressFooterButton = function(button) {
        const action = footerActions[button];
        if (action === undefined) {
            return 'default';
        }
        if (action === null) {
            return 'unassigned';
        }
        action();
        return 'done';
    };

    window.nx = {
        footer: {
            setAssign: function(button, label, action) { footerActions[button.toUpperCase()] = action; },
            unsetAssign: function(button) { footerActions[button.toUpperCase()] = null; },
            setFixed: function() {},
        },
        playReport: {
            incrementCounter: function() {},
            setCounterSetIdentifier: function() {},
        },
        addEventListener: function(type, listener, options) { window.addEventListener(type, listener, options); },
        endApplet: function() { NxEmuPage.endApplet(); },
        playSystemSe: function() {},
        sendMessage: function() {},
        setCursorScrollSpeed: function() {},
    };

    // Pages are drawn for the console's 1280x720 screen.
    function useSwitchViewport(meta) {
        if (meta.nodeName === 'META' && meta.name === 'viewport') {
            meta.content = switchViewport;
        }
    }
    const viewportWatch = new MutationObserver(function(changes) {
        changes.forEach(function(change) { change.addedNodes.forEach(useSwitchViewport); });
    });
    viewportWatch.observe(document, { childList: true, subtree: true });
    document.addEventListener('DOMContentLoaded', function() {
        viewportWatch.disconnect();
        if (document.querySelector('meta[name=viewport]') === null) {
            const meta = document.createElement('meta');
            meta.name = 'viewport';
            meta.content = switchViewport;
            document.head.appendChild(meta);
        }
    });
})();
