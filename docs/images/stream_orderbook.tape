# Records stream_orderbook.gif, the README's streaming demo, with VHS
# (https://github.com/charmbracelet/vhs). From the repository root, after
# `make build` and with KALSHI_API_KEY_ID and KALSHI_API_KEY_FILE exported,
# replace the tickers below with two open, busy markets, then run:
#   vhs docs/images/stream_orderbook.tape
#   ffmpeg -i docs/images/stream_orderbook.gif -vf "fps=5,split[a][b];[a]palettegen=max_colors=8:stats_mode=diff[p];[b][p]paletteuse=dither=none:diff_mode=rectangle" small.gif
#   mv small.gif docs/images/stream_orderbook.gif
Output docs/images/stream_orderbook.gif
Set Shell "bash"
Set FontSize 13
Set Width 900
Set Height 220
Set Padding 14
Set TypingSpeed 25ms

Hide
Type "export PS1='$ ' && clear"
Enter
Show

Type "build/examples/example_stream_orderbook KXETH15M-26DEC100545-45 KXBTCD-26DEC1006-T47799.99 2>/dev/null"
Sleep 400ms
Enter
Sleep 10s
Ctrl+C
Sleep 1s
