R"loops(
{"type":"cue","key_id":"ce31a195220116b15967f42ac0099728","key":"event:/loop/a","kind":"loop-start","group":"SFX","pitch":1,"volume":1}
{"type":"cue","key_id":"6fcd57e83ee70d4faff521f924a2183c","key":"event:/loop/b","kind":"loop-start","group":"SFX","pitch":1,"volume":1}
# connected sfx=1 music=1
{"type":"cue","key_id":"ce31a195220116b15967f42ac0099728","key":"event:/loop/a","kind":"loop-stop","group":"SFX","pitch":0.5,"volume":0.25}
# one-stopped sfx=1 music=1
{"type":"groups","gains":{"Music":0},"snapshot":false}
# music-muted sfx=1 music=0
{"type":"groups","gains":{"Music":1},"snapshot":false}
# music-restored sfx=1 music=1
{"type":"groups","gains":{"SFX":0},"snapshot":false}
# sfx-muted sfx=0 music=1
{"type":"groups","gains":{"SFX":1},"snapshot":false}
{"type":"cue","key_id":"4bf5122f344554c53bde2ebb8cd2b7e3","key":"","kind":"loop-stop-all","group":"SFX","pitch":1,"volume":1}
{"type":"cue","key_id":"0e33c394b0c5344536b2ed7a1eba1bf3","key":"event:/loop/c","kind":"loop-start","group":"SFX","pitch":1,"volume":1}
# sfx-restored sfx=1 music=1
{"type":"cue","key_id":"0e33c394b0c5344536b2ed7a1eba1bf3","key":"event:/loop/c","kind":"loop-stop","group":"SFX","pitch":0.5,"volume":0.25}
# all-stopped sfx=0 music=1
)loops"
