#pragma once

namespace LlamaCpp::Constants {
    const char LLAMA_SETTINGS_GROUP[] = "LlamaCpp";
    const char LLAMACPP_PROJECT_SETTINGS_ID[] = "LlamaCpp.Project.Settings";
    const char ENABLE_LLAMACPP[] = "LlamaCpp.EnableLlamaCpp";
    const char LLAMACPP_USE_GLOBAL_SETTINGS[] = "LlamaCpp.UseGlobalSettings";
    const char LLAMACPP_PROJECT_SANDBOX_COMMANDS[] = "LlamaCpp.SandboxCommands";
    const char LLAMACPP_PROJECT_LOAD_PROJECT_INSTRUCTIONS[]
        = "LlamaCpp.LoadProjectInstructions";

    const char LLAMACPP_TOGGLE_ENABLE_DISABLE[] = "LlamaCpp.ToggleEnableDisable";
    const char LLAMACPP_TOGGLE_AUTOFIM[] = "LlamaCpp.ToggleAutoFIM";
    const char LLAMACPP_REQUEST_SUGGESTION[] = "LlamaCpp.RequestSuggestion";
    const char LLAMACPP_NEXT_COMPLETION[] = "LlamaCpp.NextCompletion";
    const char LLAMACPP_PREV_COMPLETION[] = "LlamaCpp.PrevCompletion";
    const char LLAMACPP_SHOW_SERVER_STATUS[] = "LlamaCpp.ShowServerStatus";
    const char LLAMACPP_TOGGLE_SERVER[] = "LlamaCpp.ToggleServer";
    const char LLAMACPP_MODELS_MENU[] = "LlamaCpp.ModelsMenu";
    const char LLAMACPP_TOGGLE_SELECTION_PROMPT_BUTTON[] = "LlamaCpp.ToggleSelectionPromptButton";
    const char LLAMACPP_SHOW_PREFERENCES[] = "LlamaCpp.ShowPreferences";

    const char LLAMACPP_MENU_ID[] = "LlamaCpp.Menu";
    const char LLAMACPP_NEW_CONVERSATION[] = "LlamaCpp.NewConversation";

    const char LLAMACPP_FIM_OPTIONS_ID[] = "LlamaCpp.Fim";
    const char LLAMACPP_CHAT_OPTIONS_ID[] = "LlamaCpp.Chat";
    const char LLAMACPP_WEBSEARCH_OPTIONS_ID[] = "LlamaCpp.WebSearch";
    const char LLAMACPP_PROMPTS_OPTIONS_ID[] = "LlamaCpp.Prompts";
    const char LLAMACPP_TOOLS_OPTIONS_ID[] = "LlamaCpp.Tools";
    const char LLAMACPP_SKILLS_OPTIONS_ID[] = "LlamaCpp.Skills";
    const char LLAMACPP_SANDBOX_OPTIONS_ID[] = "LlamaCpp.Sandbox";
    const char LLAMACPP_SERVER_OPTIONS_ID[] = "LlamaCpp.Server";
    const char LLAMACPP_OUTPUT_PANE_ID[] = "LlamaCppOutput";
    const char LLAMACPP_OUTPUT_PANE_CONTEXT_ID[] = "LlamaCpp.ServerOutputPane";
    const char LLAMACPP_OUTPUT_PANE_ZOOM_KEY[] = "LlamaCpp/ServerOutput/Zoom";
    const char LLAMACPP_OUTPUT_PANE_FILTER_KEY[] = "LlamaCpp.ServerOutput.Filter";
    const char LLAMACPP_GENERAL_OPTIONS_CATEGORY[] = "ZY.LlamaCpp";
    const char LLAMACPP_GENERAL_OPTIONS_DISPLAY_CATEGORY[] = "LlamaCpp";

    const char LLAMACPP_VIEWER_ID[] = "LlamaCpp.ChatViewer";
    const char LLAMACPP_TEXT_CONTEXT[] = "LlamaCpp.Chat.Viewer.Text";
    const char LLAMACPP_CHAT_MIME_TYPE[] = "text/x-llama.qtcreator";
    const char LLAMACPP_SEND_ACTION[] = "LlamaCpp.Chat.Send";

    const char LLAMACPP_CONVERSATIONS_VIEW_ID[] = "llama.cpp Conversations";

    const char LLAMACPP_LOCATOR_ID[] = "LlamaCpp.Locator";

    // Pseudo-model: the "assistant" is a human typing Markdown in a split
    // editor next to the chat, so the chat doubles as a Markdown editor.
    const char HUMAN_EDITOR_MODEL_ID[] = "human-editor";

    // Task type of a model download (the Core::ProgressManager task).
    const char LLAMACPP_TASK_MODEL_DOWNLOAD[] = "LlamaCpp.Task.ModelDownload";

    // Task type of a model integrity check (the Core::ProgressManager task).
    const char LLAMACPP_TASK_MODEL_VERIFY[] = "LlamaCpp.Task.ModelVerify";

} // namespace LlamaCpp::Constants
