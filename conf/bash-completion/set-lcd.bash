#!/bin/bash

source /boot/config.txt > /dev/null 2>&1

# 判断是否保存了与overlay_prefix相同的设备树，有才允许该lcd的名称自动补全
# /usr/bin/set-lcd 是指向 <仓库>/bin/set-lcd 的软链，仓库根为其上两级
link_path=$(readlink -f /usr/bin/set-lcd)
dir_path=$(dirname "$(dirname "$link_path")")
if [ ! -d "$dir_path/tft" ]; then
    return 0
fi
for dir in $(ls -d "$dir_path/tft/"*/ 2>/dev/null); do
    if [ -d "$dir/dtb" ]; then
        for file in $(ls "$dir/dtb/"*); do
            if [[ $file == *"$overlay_prefix"* ]]; then
                files+="$(basename $dir) "
            fi
        done
    fi
done


_lcd_set () {
    local cur=${COMP_WORDS[COMP_CWORD]}
    if [ $COMP_CWORD -eq 1 ]; then
        COMPREPLY=($(compgen -W "$files" -- $cur))
    elif [ $COMP_CWORD -eq 2 ]; then
        local functions=$(grep -oP '^[^_]\w+\s*\(\)' /usr/bin/set-lcd | sed 's/()//')
        COMPREPLY=($(compgen -W "$functions" -- $cur))
    elif [ $COMP_CWORD -eq 3 ]; then
        local function_name=${COMP_WORDS[2]}
        local variable_name="${function_name}_switch"
        local variable_value=$(grep -oP "(?<=^$variable_name=\").*?(?=\")" /usr/bin/set-lcd)
        COMPREPLY=($(compgen -W "$variable_value" -- $cur))
    fi
}

complete -F _lcd_set set-lcd
