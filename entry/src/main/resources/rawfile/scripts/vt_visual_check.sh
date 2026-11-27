#!/usr/bin/env bash
# StarShell single-screen VT visual verification (TrueColor, SGR, CJK, Ligatures, Color Emoji, OSC 8).

printf '\033[2J\033[H'
printf '\033[1;38;2;125;207;255mStarShell VT Visual Check\033[0m  '
printf '\033]8;;https://github.com\033\\[OSC8 Link: GitHub]\033]8;;\033\\\n'

# 1. 24-bit TrueColor gradient
printf 'TrueColor: '
for i in $(seq 0 35); do
  r=$((255 - i * 7))
  g=$((i * 7))
  b=$((128 + (i % 12) * 10))
  printf '\033[48;2;%d;%d;%dm \033[0m' "$r" "$g" "$b"
done
printf '\n'

# 2. SGR styles
printf 'SGR: \033[1mBold\033[0m \033[2mDim\033[0m \033[3mItalic\033[0m \033[4mUnderline\033[0m \033[4:3mCurly\033[0m \033[7mInverse\033[0m \033[9mStrike\033[0m\n'

# 3. Programming ligatures & Color Emoji
printf 'Ligatures: ->  !==  >=  ===  =>  ::  <=\n'
printf 'Emoji:     🚀  ✅  🧑‍💻  🔥  📦\n'

# 4. CJK table alignment
printf '+----------+----------+----------+\n'
printf '| 模块     | 状态     | 说明     |\n'
printf '+----------+----------+----------+\n'
printf '| Vulkan   | 正常     | 120Hz    |\n'
printf '| Ghostty  | 正常     | OSC 133  |\n'
printf '+----------+----------+----------+\n'
