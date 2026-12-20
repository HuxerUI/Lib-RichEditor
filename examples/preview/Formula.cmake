include_guard(GLOBAL)

function(draftspan_use_formula target_name)
    huxerui_use_library(${target_name}
            TARGET HuxerUI::Formula
            URL "https://github.com/HuxerUI/Lib-Formula.git"
            COMMIT "1f5dffbea3afe0d7bdc8100cf488654eb9cd20ab"
    )
endfunction()
