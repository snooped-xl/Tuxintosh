# Compatibility fixes

Start with the failing application. Trace the failure to a shared API or service and reproduce it with a small independent caller. Fix that layer so other clients benefit too. Prefer a capability check or a specific failing request over a list of product names or installation paths.

Include a regression test for the failure and a control that exercises working behavior. Keep user consent, security checks, application data and explicit device choices intact. Use synthetic material for capture tests. Keep private recordings, account data, local paths and development tools out of commits.

Report what you measured and where. Separate tests of an individual component from tests through the launcher or a live session. For streaming, distinguish a preview, an encoded file and frames decoded at a receiver.
