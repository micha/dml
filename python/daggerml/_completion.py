"""Generate a standalone Bash completer from the CLI's argparse tree."""

import argparse
import shlex


def bash(parser):
    """Render static parser metadata and a builtin-only Bash interpreter."""
    nodes = []
    rules = [None, 'directory', 'file']

    def rule(action):
        value = (tuple(str(choice) for choice in action.choices)
                 if action.choices is not None else getattr(action, 'completion', None))
        if value not in rules:
            rules.append(value)
        return rules.index(value)

    def count(action):
        if action.nargs is None or action.nargs == '?':
            return 1
        if isinstance(action.nargs, int):
            return action.nargs
        raise ValueError(f'unsupported completion arity: {action.nargs!r}')

    def visit(current):
        index = len(nodes)
        data = {name: [] for name in ('option_names', 'option_counts', 'option_rules',
                                     'position_counts', 'position_rules',
                                     'command_names', 'command_nodes')}
        nodes.append(data)
        for action in current._actions:
            if isinstance(action, argparse._SubParsersAction):
                for name, child in action.choices.items():
                    data['command_names'].append(name)
                    data['command_nodes'].append(visit(child))
            elif action.option_strings:
                for name in action.option_strings:
                    data['option_names'].append(name)
                    data['option_counts'].append(count(action))
                    data['option_rules'].append(rule(action))
            else:
                data['position_counts'].append(count(action))
                data['position_rules'].append(rule(action))
        return index

    visit(parser)
    lines = ['# Bash completion for dml (Bash 4.3+ for paths). Generated from argparse.',
             '# Save this output and source it; Tab never invokes dml or another program.',
             '_dml_completion_load() {', '    case $1 in']
    for index, data in enumerate(nodes):
        lines.append(f'        {index})')
        for name, values in data.items():
            lines.append(f'            {name}=({" ".join(shlex.quote(str(value)) for value in values)})')
        lines.append('            ;;')
    lines += ['    esac', '}', '', '_dml_completion_value() {',
              '    local rule=$1 value=$2 prefix=$3 candidate', '    local -a values',
              '    case $rule in', '        0) return 0 ;;',
              '        1) _dml_completion_files directory "$value" "$prefix" "${trim:-}" "${home_tilde:-0}"; return 0 ;;',
              '        2) _dml_completion_files file "$value" "$prefix" "${trim:-}" "${home_tilde:-0}"; return 0 ;;']
    for index, choices in enumerate(rules[3:], 3):
        if not isinstance(choices, tuple):
            raise ValueError(f'unknown completion hint: {choices!r}')
        lines.append(f'        {index}) values=({" ".join(shlex.quote(value) for value in choices)}) ;;')
    lines += ['    esac', '    for candidate in "${values[@]}"; do',
              '        [[ $candidate == "$value"* ]] && COMPREPLY+=("$prefix$candidate")',
              '    done', '    return 0', '}', _BASH]
    return '\n'.join(lines)


_BASH = r'''
# Quoted glob prefixes preserve spaces, newlines and shell metacharacters. No
# eval, command substitution, external program or bash-completion is needed.
_dml_completion_files() {
    local kind=$1 value=$2 prefix=$3 trim=$4 home_tilde=$5 candidate search=$2 home_prefix=0 failglob=0 directory
    local -a matches
    # noquote was added in Bash 4.3. Older shells keep static completions but
    # must not fall back to Readline's unsafe filename quoting. Never search
    # PATH for compopt (which is also absent in Bash 3.2).
    (( BASH_VERSINFO[0] > 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] >= 3) )) || return 0
    builtin compgen -A enabled compopt >/dev/null || return 0
    if [[ $value == '~/'* || $value == '~' ]]; then
        search=${HOME:-}/
        [[ $value == '~/'* ]] && search+=${value:2}
        home_prefix=1
    fi
    if builtin shopt -q failglob; then
        failglob=1
        builtin shopt -u failglob
    fi
    matches=("$search"*)
    (( failglob )) && builtin shopt -s failglob
    # Readline's filename quoting can leave $() active inside double quotes.
    # Render shell-safe words ourselves, only in a live completion context.
    if builtin compopt +o filenames -o noquote 2>/dev/null; then quote_paths=1; fi
    for candidate in "${matches[@]}"; do
        [[ -e $candidate || -L $candidate ]] || continue
        [[ $kind != directory || -d $candidate ]] || continue
        directory=0
        if [[ -d $candidate ]]; then
            directory=1
            builtin compopt -o nospace 2>/dev/null || :
        fi
        # Tilde expands only at an unquoted word start, not in -R~/path,
        # --repo=~/path or "~/path". Keep those paths absolute for Readline.
        if (( home_prefix && home_tilde )) && [[ -z $prefix ]]; then
            candidate="~/${candidate#"${HOME:-}/"}"
        fi
        # Live replies are quoted manually, so Readline will not add a slash.
        if (( directory )) && { (( quote_paths )) || [[ $prefix != "$trim" ]]; }; then
            candidate+=/
        fi
        COMPREPLY+=("$prefix$candidate")
    done
    return 0
}

# COMP_WORDS retains shell quoting. Remove only quoting syntax, never evaluate
# expansions. In particular, text containing $(), backticks or arithmetic is data.
_dml_completion_unquote() {
    local text=$1 char quote='' i=0
    unquoted=
    quote_prefix=
    while (( i < ${#text} )); do
        char=${text:i:1}
        if [[ $quote == "'" ]]; then
            if [[ $char == "'" ]]; then quote=; else unquoted+=$char; fi
        elif [[ $char == '\' && $quote != "'" ]]; then
            (( i += 1 ))
            if (( i < ${#text} )); then
                char=${text:i:1}
                if [[ $quote == '"' && $char != '$' && $char != '`' &&
                      $char != '"' && $char != '\' && $char != $'\n' ]]; then
                    unquoted+='\'
                fi
                [[ $char == $'\n' ]] || unquoted+=$char
            fi
        elif [[ $char == '"' ]]; then
            if [[ $quote == '"' ]]; then
                quote=
            else
                quote='"'
                quote_prefix=$unquoted
            fi
        elif [[ $char == "'" && -z $quote ]]; then
            quote="'"
            quote_prefix=$unquoted
        else
            unquoted+=$char
        fi
        (( i += 1 ))
    done
    active_quote=$quote
    [[ -n $quote ]] || quote_prefix=
    return 0
}

_dml_completion() {
    local node=0 position=0 position_used=0 remaining=0 pending_rule=0 end_options=0
    local i j index word current option prefix='' trim='' unquoted quote_prefix join_next=0 found home_tilde=0
    local quote_paths=0 active_quote='' candidate escaped quote_index
    local line=${COMP_LINE:-} offset=0 gap char adjacent gap_text joined_quote='' split_index escaped_char
    local -a words=() option_names=() option_counts=() option_rules=()
    local -a position_counts=() position_rules=() command_names=() command_nodes=()
    COMPREPLY=()
    builtin compopt +o filenames +o nospace +o noquote 2>/dev/null || :

    # Bash normally splits '=' and ':' into COMP_WORDS of their own. Rejoin
    # those pieces locally, leaving COMP_WORDBREAKS unchanged. trim remembers
    # which prefix Readline already has when replacing only the current piece.
    for (( i=0; i <= COMP_CWORD; i++ )); do
        word=${COMP_WORDS[i]}
        gap=0
        gap_text=
        adjacent=1
        if [[ -n $line ]]; then
            while (( offset < ${#line} )); do
                char=${line:offset:1}
                [[ $char == ' ' || $char == $'\t' || $char == $'\n' ]] || break
                (( offset += 1 ))
                gap=1
                gap_text+=$char
            done
            if [[ ${line:offset:${#word}} == "$word" ]]; then
                (( offset += ${#word} )) || :
                adjacent=$((1 - gap))
            else
                line=
            fi
        fi
        index=$((${#words[@]} - 1))
        _dml_completion_unquote "$word"
        # Bash 4.3 may attach an opening quote to a break token (=\"), split
        # its quoted value at spaces, then merge later arguments into the piece
        # containing the closing quote. Repair only that active-quote case.
        if [[ -n $joined_quote && $index -ge 1 && -n $line ]]; then
            words[index]+=$gap_text
            escaped_char=0
            for (( split_index=0; split_index < ${#word}; split_index++ )); do
                char=${word:split_index:1}
                if (( escaped_char )); then
                    escaped_char=0
                elif [[ $char == '\' && $joined_quote != "'" ]]; then
                    escaped_char=1
                elif [[ $char == "$joined_quote" ]]; then
                    joined_quote=
                elif [[ -z $joined_quote && ( $char == "'" || $char == '"' ) ]]; then
                    joined_quote=$char
                elif [[ -z $joined_quote && ( $char == ' ' || $char == $'\t' || $char == $'\n' ) ]]; then
                    if [[ -n ${words[index]} ]]; then words+=(''); (( index += 1 )); fi
                    (( i == COMP_CWORD )) && trim=
                    continue
                elif [[ -z $joined_quote && ( $char == '=' || $char == ':' ) ]] && (( i == COMP_CWORD )); then
                    _dml_completion_unquote "${words[index]}$char"
                    trim=$unquoted
                fi
                words[index]+=$char
            done
            join_next=0
        elif [[ -n $unquoted && $unquoted != *[!=:]* && $index -ge 1 && $adjacent == 1 ]]; then
            words[index]+=$word
            join_next=1
            (( i == COMP_CWORD )) && trim=${words[index]}
        elif (( join_next && adjacent )); then
            (( i == COMP_CWORD )) && trim=${words[index]}
            words[index]+=$word
            join_next=0
        else
            words+=("$word")
            join_next=0
        fi
        _dml_completion_unquote "${words[${#words[@]}-1]}"
        joined_quote=$active_quote
    done
    _dml_completion_unquote "$trim"
    trim=$unquoted
    _dml_completion_load "$node"
    for (( i=1; i < ${#words[@]} - 1; i++ )); do
        _dml_completion_unquote "${words[i]}"
        word=$unquoted
        if (( remaining )); then
            remaining=$((remaining - 1))
            continue
        fi
        if (( !end_options )); then
            if [[ $word == -- ]]; then
                end_options=1
                continue
            fi
            option=$word
            if [[ $word == --*=* ]]; then
                option=${word%%=*}
            elif [[ $word == -?* && $word != --* && ${#word} -gt 2 ]]; then
                option=${word:0:2}
            fi
            found=0
            for (( j=0; j < ${#option_names[@]}; j++ )); do
                if [[ $option == "${option_names[j]}" ]]; then
                    remaining=${option_counts[j]}
                    pending_rule=${option_rules[j]}
                    if [[ $option != "$word" ]]; then
                        (( remaining == 1 )) || return 0
                        remaining=0
                    fi
                    found=1
                    break
                fi
            done
            (( found )) && continue
            [[ $word != -* ]] || return 0
        fi
        if (( position < ${#position_counts[@]} )); then
            (( position_used += 1 ))
            if (( position_used >= position_counts[position] )); then
                (( position += 1 ))
                position_used=0
            fi
        elif (( ${#command_names[@]} )); then
            found=0
            for (( j=0; j < ${#command_names[@]}; j++ )); do
                if [[ $word == "${command_names[j]}" ]]; then
                    node=${command_nodes[j]}
                    _dml_completion_load "$node"
                    position=0
                    position_used=0
                    found=1
                    break
                fi
            done
            (( found )) || return 0
        else
            return 0
        fi
    done
    word=${words[${#words[@]}-1]}
    [[ $word == '~'* ]] && home_tilde=1
    _dml_completion_unquote "$word"
    current=$unquoted
    # An active quote also limits Readline's replacement span, e.g. -R"path.
    [[ -z $quote_prefix ]] || trim=$quote_prefix
    if (( remaining )); then
        _dml_completion_value "$pending_rule" "$current" ''
    else
        if (( !end_options )); then
            option=
            prefix=
            if [[ $current == --*=* ]]; then
                option=${current%%=*}
                prefix=$option=
            elif [[ $current == -?* && $current != --* && ${#current} -gt 2 ]]; then
                option=${current:0:2}
                prefix=$option
            fi
            if [[ -n $option ]]; then
                for (( j=0; j < ${#option_names[@]}; j++ )); do
                    if [[ $option == "${option_names[j]}" && ${option_counts[j]} == 1 ]]; then
                        _dml_completion_value "${option_rules[j]}" "${current#"$prefix"}" "$prefix"
                        break
                    fi
                done
            else
                for option in "${option_names[@]}"; do
                    [[ $option == "$current"* ]] && COMPREPLY+=("$option")
                done
            fi
        fi
        if [[ $current != -* || $end_options == 1 ]]; then
            if (( position < ${#position_rules[@]} )); then
                _dml_completion_value "${position_rules[position]}" "$current" ''
            else
                for word in "${command_names[@]}"; do
                    [[ $word == "$current"* ]] && COMPREPLY+=("$word")
                done
            fi
        fi
    fi
    for (( j=0; j < ${#COMPREPLY[@]}; j++ )); do
        candidate=${COMPREPLY[j]#"$trim"}
        if (( quote_paths )); then
            # Preserve plain names and stable common prefixes across repeated
            # Tabs. Whole-word quotes would leave an ambiguous prefix inside a
            # new quote on every invocation. Avoid printf %q's ANSI-C syntax,
            # which the literal word parser deliberately does not evaluate.
            escaped=
            for (( quote_index=0; quote_index < ${#candidate}; quote_index++ )); do
                char=${candidate:quote_index:1}
                case $char in
                    $'\n') escaped+="'$char'" ;;
                    [[:space:]]|\\|\'|\"|\$|\`|\&|\;|\||\<|\>|\(|\)|\{|\}|\[|\]|\*|\?|\!|\#|\~)
                        if [[ $char == '~' && $quote_index == 0 && $candidate == '~/'* ]] && (( home_tilde )); then
                            escaped+=$char
                        else
                            escaped+="\\$char"
                        fi ;;
                    *) escaped+=$char ;;
                esac
            done
            candidate=$escaped
            # Readline removes one matching quote pair from a reply. Another
            # pair closes/reopens the input quote around our quoted shell word.
            if [[ -n $active_quote ]]; then
                candidate=$active_quote$active_quote$candidate$active_quote$active_quote
            fi
        fi
        COMPREPLY[j]=$candidate
    done
    return 0
}

builtin complete -F _dml_completion dml
'''
