include_guard(GLOBAL)

function(draftspan_use_formula target_name)
    huxerui_use_library(${target_name}
            TARGET HuxerUI::Formula
            URL "https://github.com/HuxerUI/Lib-Formula.git"
            COMMIT "8ff2affb566ea15af4c512928ef62a4359a643af"
    )
endfunction()
