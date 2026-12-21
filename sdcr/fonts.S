/* Link the faces into the app. No dependency on fonts installed by MainOS,
 * or on reopening files on the removable card during an operation. */
.section .rodata.nunito,"a",@progbits
.balign 4
.global nunito550, nunito550_end, nunito750, nunito750_end
nunito550:
.incbin ".build/recovery/nunito/Nunito-550.ttf"
nunito550_end:
.balign 4
nunito750:
.incbin ".build/recovery/nunito/Nunito-750.ttf"
nunito750_end:
.section .note.GNU-stack,"",@progbits
