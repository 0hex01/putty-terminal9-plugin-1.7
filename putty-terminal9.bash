# terminal9-reload-on-install
# putty-terminal9: real PuTTY program embedded in Terminal9 panes via XEmbed.
[[ ${BASH_VERSION-} ]] || return 0

# Kodachi permits some passwordless sudo commands. Check the same operation
# without a ticket, then require fresh validation on every launch.
_terminal9_putty_authenticate() {
    # Inside a 9sandbox pane sudo cannot run (no_new_privs) and there is no
    # privilege to gate; skip the load-time password check. Installs still
    # authenticate on the host.
    if [[ ${TERMINAL9_SANDBOX-} == 1 && ${1-} != install ]]; then
        return 0
    fi
    if (( EUID == 0 )) || /usr/bin/sudo -n -k -- /usr/bin/id -u >/dev/null 2>&1; then
        printf 'putty requires a desktop user with password-protected sudo.\n' >&2
        return 1
    fi
    # Terminal9 validates sudo after confirmation. Only installation can use that ticket.
    if [[ ${1-} == install ]] && /usr/bin/sudo -n -- /usr/bin/id -u >/dev/null 2>&1; then
        return 0
    fi
    /usr/bin/sudo -k -- /usr/bin/id -u >/dev/null
}

_terminal9_putty_plugin_source=${BASH_SOURCE[0]}
_terminal9_putty_plugin_dir=${_terminal9_putty_plugin_source%/*}
[[ $_terminal9_putty_plugin_dir == "$_terminal9_putty_plugin_source" ]] &&
    _terminal9_putty_plugin_dir=.
_terminal9_putty_plugin_dir=$(
    cd -- "$_terminal9_putty_plugin_dir" 2>/dev/null && pwd -P
)
[[ -n $_terminal9_putty_plugin_dir ]] ||
    _terminal9_putty_plugin_dir=$HOME/CascadeProjects/putty-terminal9-plugin-1.7
unset _terminal9_putty_plugin_source

_terminal9_putty_resolve_root() {
    local candidate
    local installed=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    for candidate in \
        "${PUTTY_TERMINAL_PLUGIN_ROOT:-}" \
        "$_terminal9_putty_plugin_dir" \
        "$HOME/CascadeProjects/terminal9-kodachi/putty-terminal9-plugin-1.7" \
        "$HOME/CascadeProjects/putty-terminal9-plugin-1.7"; do
        [[ -n $candidate ]] || continue
        [[ $candidate -ef $installed ]] && continue
        if [[ -f $candidate/putty-terminal9.c &&
              -f $candidate/Makefile.t9 || -f $candidate/putty-terminal9.so ]]; then
            (cd -- "$candidate" 2>/dev/null && pwd -P)
            return
        fi
    done
}

_terminal9_putty_resolve_putty_dir() {
    local candidate
    for candidate in \
        "${PUTTY_DIR:-}" \
        "$1/putty" \
        "$1/../putty" \
        "$HOME/CascadeProjects/putty"; do
        [[ -n $candidate ]] || continue
        if [[ -x $candidate/build/putty ]]; then
            (cd -- "$candidate" 2>/dev/null && pwd -P)
            return
        fi
    done
}

_terminal9_putty_resolve_terminal9() {
    if [[ ${TERMINAL9_NATIVE_PLUGIN_SUPPORTED:-} == 1 &&
            -n ${TERMINAL9_BIN:-} && -x $TERMINAL9_BIN ]]; then
        printf '%s\n' "$TERMINAL9_BIN"
        return
    fi
    local host version
    for version in 3.1_kodachi 3.1 3.0_kodachi 3.0 2.8.18 2.8.17 2.8.10 2.8.8 2.8.7 2.8.6 2.8.5; do
        host=$HOME/CascadeProjects/terminal9-$version/terminal9
        if [[ -f $host && -x $host ]]; then
            printf '%s\n' "$host"
            return
        fi
    done
    if [[ -n ${TERMINAL9_BINARY:-} && -x $TERMINAL9_BINARY ]]; then
        printf '%s\n' "$TERMINAL9_BINARY"
    elif [[ -z ${TERMINAL9_PANE_SOCKET:-} ]]; then
        type -P terminal9 || [[ ! -x $HOME/.local/bin/terminal9 ]] ||
            printf '%s\n' "$HOME/.local/bin/terminal9"
    fi
}

_terminal9_putty_write_cleanup_manifest() {
    local plugin_dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    local manifest=$plugin_dir/putty-terminal9.bash.manifest temporary
    [[ -d $plugin_dir && ! -L $plugin_dir ]] || return 0
    if [[ -e $manifest && ( ! -f $manifest || ! -w $manifest ||
          -L $manifest || -d $manifest ) ]]; then
        printf 'PuTTY Terminal: unsafe plugin cleanup manifest path: %s\n' \
            "$manifest" >&2
        return 1
    fi
    temporary=$(mktemp "$plugin_dir/.putty-terminal-cleanup.XXXXXX") || return 1
    {
        printf 'terminal9-plugin-cleanup-v1\n'
        printf '# version 1.7\n'
        printf 'file putty-terminal9.so\n'
        printf 'file putty-terminal9-app\n'
        printf 'file putty\n'
        printf 'file putty-test-server.py\n'
        printf 'file putty-localdemo\n'
        printf 'data putty-terminal9\n'
    } > "$temporary" &&
        mv -f -- "$temporary" "$manifest" || {
            rm -f -- "$temporary"
            printf 'PuTTY Terminal: could not register the plugin cleanup manifest.\n' >&2
            return 1
        }
}

_terminal9_putty_prepare_module() {
    local root putty_dir module plugin_dir installed_module
    plugin_dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    installed_module=$plugin_dir/putty-terminal9.so
    root=${1:-$(_terminal9_putty_resolve_root)}
    if [[ -z $root || ! -d $root || $root -ef $plugin_dir || -L $plugin_dir ]]; then
        printf 'Install putty from its complete source bundle.\n' >&2
        return 1
    fi
    module=$root/putty-terminal9.so
    if [[ ! -f $module || ( -f $root/putty-terminal9.c && ! -x $root/putty-terminal9-app ) ||
          $root/putty-terminal9.c -nt $module ||
          $root/terminal9-window-controls.h -nt $module ||
          $root/putty-terminal9-app.c -nt $module ||
          $root/Makefile.t9 -nt $module ]]; then
        if ! make -C "$root" -f Makefile.t9; then
            printf 'PuTTY Terminal: could not build the native plugin.\n' >&2
            return 1
        fi
    fi
    [[ -f $module ]] || {
        printf 'PuTTY Terminal: plugin build did not produce %s.\n' \
            "$module" >&2
        return 1
    }
    if [[ ! -f $installed_module ]] || ! cmp -s "$module" "$installed_module"; then
        if ! install -DTm755 -- "$module" "$installed_module"; then
            printf 'PuTTY Terminal: could not install the native plugin to %s.\n' \
                "$plugin_dir" >&2
            return 1
        fi
    fi
    # standalone binary alongside the module (like clientweb's helper)
    local app=$root/putty-terminal9-app installed_app=$plugin_dir/putty-terminal9-app
    if [[ -f $app ]] && { [[ ! -x $installed_app ]] || ! cmp -s "$app" "$installed_app"; }; then
        install -DTm755 -- "$app" "$installed_app" || return 1
    fi
    # the patched real putty binary the plugin embeds; find_putty_bin()
    # falls back to this exact path inside the plugin
    putty_dir=$(_terminal9_putty_resolve_putty_dir "$root")
    local installed_putty=$plugin_dir/putty
    if [[ -z $putty_dir && ! -x $installed_putty ]] && ! type -P putty9 >/dev/null; then
        printf 'PuTTY Terminal requires the patched putty/build/putty binary.\n' >&2
        return 1
    fi
    if [[ -n $putty_dir && -x $putty_dir/build/putty ]] &&
       { [[ ! -x $installed_putty ]] || ! cmp -s "$putty_dir/build/putty" "$installed_putty"; }; then
        install -DTm755 -- "$putty_dir/build/putty" "$installed_putty" || return 1
    fi
    # keep the pane-side command file (9help/putty) current too
    local installed_bash=$plugin_dir/putty-terminal9.bash
    if [[ -f $root/putty-terminal9.bash ]] && ! cmp -s -- \
            "$root/putty-terminal9.bash" "$installed_bash" 2>/dev/null; then
        install -DTm600 -- "$root/putty-terminal9.bash" "$installed_bash" || return 1
    fi
    install -DTm600 -- "$root/test-server.py" "$plugin_dir/putty-test-server.py" || return 1
    install -DTm600 -- "$root/sessions/localdemo" "$plugin_dir/putty-localdemo" || return 1
    local sess_dir="$HOME/.putty/sessions"
    mkdir -p -- "$sess_dir" || return 1
    if [[ ! -e $sess_dir/localdemo && ! -L $sess_dir/localdemo ]]; then
        install -Tm600 -- "$root/sessions/localdemo" "$sess_dir/localdemo" || return 1
    fi
    _terminal9_putty_write_cleanup_manifest
}

# Terminal9 3.1 sources the copied launcher with the original path in scope.
if [[ ${FUNCNAME[1]-} == plugin && -n ${source_file-} ]]; then
    _terminal9_putty_authenticate install || return 1
    _terminal9_putty_prepare_module "$(dirname -- "$source_file")" || return 1
fi

putty() {
    local target="" terminal9_bin native_plugin_dir
    while (($#)); do
        case $1 in
            -*) printf 'Usage: putty [[user@]host[:port]]\n' >&2
                return 2 ;;
            *) target=$1 ;;
        esac
        shift
    done
    _terminal9_putty_authenticate || return 1
    native_plugin_dir=${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins
    if [[ ! -f $native_plugin_dir/putty-test-server.py || ! -f $native_plugin_dir/putty-localdemo ||
          ! -f $native_plugin_dir/putty-terminal9.so ]] ||
       { [[ ! -x $native_plugin_dir/putty ]] && ! type -P putty9 >/dev/null; }; then
        _terminal9_putty_prepare_module || return 1
    fi
    terminal9_bin=$(_terminal9_putty_resolve_terminal9)
    if [[ -z $terminal9_bin ]]; then
        printf 'PuTTY Terminal: native plugins require Terminal9 2.8.5 or newer. Set TERMINAL9_BINARY to its executable.\n' >&2
        return 127
    fi
    # Inherit the spawning pane's privacy: env marks a private plugin pane;
    # 9private status covers a regular pane toggled private after spawn.
    local TERMINAL9_PANE_PRIVATE=${TERMINAL9_PANE_PRIVATE:-}
    if [[ $TERMINAL9_PANE_PRIVATE != 1 &&
          $(9private status 2>/dev/null) == *": on" ]]; then
        TERMINAL9_PANE_PRIVATE=1
    fi
    # Self-owned window: drop the inherited TERM9_OWNER so an ancestor
    # window's close-child-windows cannot reach the plugin window. The
    # plugin window's own pane stamps TERM9_OWNER=<this pid> instead.
    env -u TERM9_OWNER \
        TERMINAL9_WINDOW_PLUGIN=putty-terminal9 \
        TERMINAL9_PANE_PRIVATE="${TERMINAL9_PANE_PRIVATE:-}" \
        TERMINAL9_NATIVE_PLUGIN_DIR="$native_plugin_dir" \
        TERMINAL9_WINDOW_TARGET="$target" \
        CLIENTWEB_INITIAL_URL="$target" \
        /usr/bin/python3 -I "$native_plugin_dir/putty-test-server.py" --launch \
        "$terminal9_bin" "$HOME/.putty/sessions" \
        "$native_plugin_dir/putty-localdemo" 2323
}

# Backwards-compatible alias.
puttyterm() { putty "$@"; }

# Extend 9help while this plugin is loaded: register a help section and
# install the shared dispatcher — it prints the stock 9help output followed
# by every registered plugin section. Registering and redefining are
# idempotent, so plugin load/reload order can never drop or duplicate a
# section.
_terminal9_putty_help_section() {
    printf '\n'
    printf '%s\n' "PuTTY Terminal (putty)"
    cat <<'HELP'
  putty [[user@]host[:port]]
      Open the PuTTY+Terminal9 window: a Terminal9 pane on top (all 9*
      commands work) and the real PuTTY program embedded in tabs below —
      the Configuration box in the first tab, each session in its own tab.
      Inside that pane, `putty help` / `9help` lists every command.
      Test locally: putty load localdemo, then click Open and type help.
HELP
}
# Regular Terminal9 panes get plain 9help; only the plugin's own pane
# (identified by its control socket) registers the extra section.
if [[ -n ${PUTTY9_SOCKET:-} ]]; then
    case " ${TERMINAL9_9HELP_SECTIONS[*]-} " in
        *" _terminal9_putty_help_section "*) ;;
        *) TERMINAL9_9HELP_SECTIONS+=(_terminal9_putty_help_section) ;;
    esac
fi
9help() {
    command 9help "$@"
    local fn
    for fn in ${TERMINAL9_9HELP_SECTIONS[@]-}; do
        declare -F "$fn" >/dev/null 2>&1 && "$fn"
    done
}

# Executed directly (not sourced): install the plugin into Terminal9.
if [[ ${BASH_SOURCE[0]} == "${0}" ]]; then
    _terminal9_putty_authenticate || exit 1
    _terminal9_putty_prepare_module "$_terminal9_putty_plugin_dir" || exit 1
    printf 'PuTTY Terminal installed. Run putty inside Terminal9.\n'
fi
