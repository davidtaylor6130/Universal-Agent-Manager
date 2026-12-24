# Reasoning

Reasoning controls expose only effort levels actually supported by the selected provider and model, and the saved choice must be applied to execution. When a provider emits displayable reasoning or summaries, UAM renders them separately from ordinary replies with consistent disclosure. An empty choice remains provider Default when no actual default level is advertised, and provider-wide defaults do not adopt an unrelated chat’s selected model. Do not manufacture hidden reasoning or imply that an unsupported effort setting has taken effect.

Launch-configured reasoning uses the selected concrete model and a checked version from the same execution host. An explicit choice is captured in immutable host settings even when central instruction setup is disabled; changing it requires an idle runtime restart. Routed aliases and unverified model/version combinations expose only Default, and Default leaves the native setting unmodified.

OpenCode effort and model variants can be chosen at any time except during a turn, whether or not OpenCode is running. The choice is saved with the chat and shown as current; when OpenCode is stopped or still starting, UAM sends it once the session is ready and before the next message. A choice the current model does not offer stays saved but is not sent, and the menu shows the provider's own value. Choosing a model that already names its effort, such as **Model / high**, replaces the saved effort. A choice the provider refuses is forgotten and reported with its reason, so it never blocks a later message.

[Model selection](models.md) · [UI interaction](../ui/interaction.md).
