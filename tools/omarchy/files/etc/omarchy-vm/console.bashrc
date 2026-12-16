# The console's shell (/usr/lib/omarchy-vm/console). Its prompt ends in " # ".
PS1='\h:\w # '
unset PROMPT_COMMAND
export PATH=/usr/share/omarchy/bin:/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/lib/kw/bin
export OMARCHY_PATH=/usr/share/omarchy
bind 'set enable-bracketed-paste off' 2> /dev/null
alias ls='ls --color=auto'

# desk COMMAND...: run a command inside the desktop session, as its user.
desk() { /usr/lib/omarchy-vm/desk "$@"; }
