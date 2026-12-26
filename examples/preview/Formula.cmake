include_guard(GLOBAL)

function(draftspan_use_formula target_name)
    if (TARGET HuxerUI::Formula)
        huxerui_use_library(${target_name} TARGET HuxerUI::Formula)
    else ()
        huxerui_use_library(${target_name}
                TARGET HuxerUI::Formula
                URL "https://github.com/HuxerUI/Lib-Formula.git"
                COMMIT "d4317248c4f2c695e0bf5b8a5be1bc37a710686b"
        )
    endif ()
endfunction()
