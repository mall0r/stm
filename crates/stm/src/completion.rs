pub const ALL_COMMANDS: &[&str] = &[
    "doctor",
    "install",
    "twinverse",
    "channel",
    "cheevo",
    "proton",
    "update",
    "fix",
    "status",
    "launch",
    "snapshot",
    "rollback",
    "purge",
    "report",
    "logs",
    "credits",
    "completion",
    "version",
    "help",
];

pub fn gen_bash_completion() -> String {
    let cmd_list = ALL_COMMANDS.join(" ");
    format!(
        r#"#!/usr/bin/env bash
# Bash completion script for stm (Steam Tool Manager)
# Install:
#   eval "$(stm completion bash)"
#   or save to ~/.local/share/bash-completion/completions/stm

_stm_completions() {{
    local cur prev words cword
    _init_completion 2>/dev/null || {{
        cur="${{COMP_WORDS[COMP_CWORD]}}"
        prev="${{COMP_WORDS[COMP_CWORD-1]}}"
    }}

    local commands="{cmd_list}"

    if [ "$COMP_CWORD" -eq 1 ]; then
        COMPREPLY=($(compgen -W "$commands" -- "$cur"))
        return 0
    fi

    case "${{COMP_WORDS[1]}}" in
        channel)
            COMPREPLY=($(compgen -W "stable edge" -- "$cur"))
            return 0
            ;;
        twinverse|tv)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "status install fix doctor purge help" -- "$cur"))
                return 0
            fi
            ;;
        proton|wine)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "scan fix fix-all exe override help" -- "$cur"))
                return 0
            fi
            ;;
        completion|autocomplete)
            COMPREPLY=($(compgen -W "bash zsh fish" -- "$cur"))
            return 0
            ;;
        report)
            COMPREPLY=($(compgen -W "--copy --output -o" -- "$cur"))
            return 0
            ;;
        install)
            COMPREPLY=($(compgen -W "--edge --stable --64 --32" -- "$cur"))
            return 0
            ;;
        launch)
            COMPREPLY=($(compgen -W "--vanilla" -- "$cur"))
            return 0
            ;;
        cheevo|achievements)
            if [ "$COMP_CWORD" -eq 2 ]; then
                COMPREPLY=($(compgen -W "set-key" -- "$cur"))
                return 0
            fi
            ;;
    esac

    COMPREPLY=()
    return 0
}}

complete -F _stm_completions stm
"#
    )
}

pub fn gen_zsh_completion() -> &'static str {
    r#"#compdef stm
# Zsh completion script for stm (Steam Tool Manager)
# Install:
#   stm completion zsh > ~/.zfunc/_stm
#   (ensure fpath=(~/.zfunc $fpath) and autoload -Uz compinit && compinit are in ~/.zshrc)

_stm() {
    local curcontext="$curcontext" state line
    typeset -A opt_args

    _arguments -C \
        '1: :->command' \
        '*:: :->args'

    case $state in
        command)
            local -a commands
            commands=(
                'doctor:Run system health and CEF diagnostic checks'
                'install:Deploy and configure SLSsteam, Lumen, CloudRedirect'
                'twinverse:Manage isolated SLSsteam, Lumen, CloudRedirect in Twinverse sandboxes'
                'channel:View or switch active release channel (stable vs edge)'
                'cheevo:Generate Steam achievement schemas and stat tracking'
                'proton:Proton subsystem: proxy DLL overrides and UE5 redirects'
                'report:Generate diagnostic support bundle for troubleshooting'
                'logs:View sanitized recent SLSsteam logs'
                'update:Check for and install stm binary updates'
                'fix:Auto-repair permissions, lockouts, and CEF flags'
                'status:Display active architecture and hook status'
                'launch:Launch Steam via managed universal wrapper'
                'snapshot:Create an instant backup snapshot of configs and hooks'
                'rollback:Restore previous snapshot'
                'purge:Restore stock vanilla Steam and remove all hooks'
                'credits:Display upstream authors and community testers'
                'completion:Generate shell autocompletion script (bash, zsh, fish)'
                'version:Display version information'
                'help:Show help screen'
            )
            _describe -t commands 'stm commands' commands
            ;;
        args)
            case $line[1] in
                channel)
                    _values 'channel' 'stable[Stable curated channel]' 'edge[Bleeding-edge channel]'
                    ;;
                twinverse|tv)
                    if (( CURRENT == 2 )); then
                        _values 'twinverse action' \
                            'status[List Twinverse instances and hook status]' \
                            'install[Deploy isolated hooks into Twinverse instance(s)]' \
                            'fix[Repair isolated hooks in Twinverse instance(s)]' \
                            'doctor[Run diagnostics inside Twinverse instance(s)]' \
                            'purge[Remove hooks from Twinverse instance(s)]' \
                            'help[Show twinverse help]'
                    fi
                    ;;
                proton|wine)
                    if (( CURRENT == 2 )); then
                        _values 'proton action' \
                            'scan[Scan game for proxy DLLs and UE4/5 binaries]' \
                            'fix[Auto-apply overrides and redirect for an app]' \
                            'fix-all[Auto-scan and fix all installed games]' \
                            'exe[Set or clear custom redirect executable]' \
                            'override[Add or remove WINEDLLOVERRIDES entry]' \
                            'help[Show proton help]'
                    fi
                    ;;
                completion|autocomplete)
                    _values 'shell' 'bash[Bash completion script]' 'zsh[Zsh completion script]' 'fish[Fish completion script]'
                    ;;
                report)
                    _arguments \
                        '--copy[Copy diagnostic report to system clipboard]' \
                        '--output[Write report to custom output file]:filename:_files'
                    ;;
                install)
                    _arguments \
                        '--edge[Install from bleeding-edge channel]' \
                        '--stable[Install from stable channel]' \
                        '--64[Force 64-bit runtime installation]' \
                        '--32[Force 32-bit runtime installation]'
                    ;;
                launch)
                    _arguments \
                        '--vanilla[Launch unmodified stock Steam]'
                    ;;
                cheevo|achievements)
                    if (( CURRENT == 2 )); then
                        _values 'cheevo action' 'set-key[Save Steam Web API key]'
                    fi
                    ;;
            esac
            ;;
    esac
}

_stm "$@"
"#
}

pub fn gen_fish_completion() -> &'static str {
    r#"# Fish completion script for stm (Steam Tool Manager)
# Install:
#   stm completion fish > ~/.config/fish/completions/stm.fish

complete -c stm -f

# Top level commands
complete -c stm -n "__fish_use_subcommand" -a doctor -d "Run diagnostic health checks"
complete -c stm -n "__fish_use_subcommand" -a install -d "Deploy SLSsteam, Lumen, CloudRedirect"
complete -c stm -n "__fish_use_subcommand" -a twinverse -d "Manage isolated hooks in Twinverse sandboxes"
complete -c stm -n "__fish_use_subcommand" -a channel -d "View or switch release channel"
complete -c stm -n "__fish_use_subcommand" -a cheevo -d "Generate Steam achievement schemas"
complete -c stm -n "__fish_use_subcommand" -a proton -d "Proton proxy DLL & UE5 redirects"
complete -c stm -n "__fish_use_subcommand" -a report -d "Generate diagnostic support bundle"
complete -c stm -n "__fish_use_subcommand" -a logs -d "View sanitized recent SLSsteam logs"
complete -c stm -n "__fish_use_subcommand" -a update -d "Check for updates"
complete -c stm -n "__fish_use_subcommand" -a fix -d "Auto-repair environment"
complete -c stm -n "__fish_use_subcommand" -a status -d "Show active status"
complete -c stm -n "__fish_use_subcommand" -a launch -d "Launch Steam with hooks"
complete -c stm -n "__fish_use_subcommand" -a snapshot -d "Create backup snapshot"
complete -c stm -n "__fish_use_subcommand" -a rollback -d "Revert to previous snapshot"
complete -c stm -n "__fish_use_subcommand" -a purge -d "Restore stock vanilla Steam"
complete -c stm -n "__fish_use_subcommand" -a credits -d "Show upstream authors & testers"
complete -c stm -n "__fish_use_subcommand" -a completion -d "Generate shell completion script"
complete -c stm -n "__fish_use_subcommand" -a version -d "Print version"
complete -c stm -n "__fish_use_subcommand" -a help -d "Show help"

# Subcommands
complete -c stm -n "__fish_seen_subcommand_from channel" -a "stable edge"
complete -c stm -n "__fish_seen_subcommand_from twinverse" -a "status install fix doctor purge help"
complete -c stm -n "__fish_seen_subcommand_from proton" -a "scan fix fix-all exe override help"
complete -c stm -n "__fish_seen_subcommand_from completion" -a "bash zsh fish"
complete -c stm -n "__fish_seen_subcommand_from report" -l copy -d "Copy report to clipboard"
complete -c stm -n "__fish_seen_subcommand_from report" -l output -r -d "Specify output filename"
complete -c stm -n "__fish_seen_subcommand_from install" -l edge -d "Install from edge channel"
complete -c stm -n "__fish_seen_subcommand_from install" -l stable -d "Install from stable channel"
complete -c stm -n "__fish_seen_subcommand_from launch" -l vanilla -d "Launch stock Steam"
"#
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn completions_contain_expected_commands() {
        let bash = gen_bash_completion();
        let zsh = gen_zsh_completion();
        let fish = gen_fish_completion();
        for cmd in ALL_COMMANDS {
            assert!(bash.contains(cmd), "bash missing {cmd}");
            assert!(zsh.contains(cmd), "zsh missing {cmd}");
            assert!(fish.contains(cmd), "fish missing {cmd}");
        }
    }
}
