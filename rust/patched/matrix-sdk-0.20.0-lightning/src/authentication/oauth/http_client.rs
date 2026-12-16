// Copyright 2025 Kévin Commaille
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

//! HTTP client and helpers for making OAuth 2.0 requests.

use std::sync::{
    Arc, Mutex,
    atomic::{AtomicBool, Ordering},
};
use std::time::Duration;

use matrix_sdk_base::BoxFuture;
use oauth2::{
    AsyncHttpClient, ErrorResponse, HttpClientError, HttpRequest, HttpResponse, RequestTokenError,
};
use oauth2_reqwest::ReqwestClient;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RateLimitNotice {
    Waiting(u64),
    Exhausted,
}

pub(super) type RateLimitListener = Arc<dyn Fn(RateLimitNotice) + Send + Sync>;

/// An HTTP client for making OAuth 2.0 requests.
#[derive(Clone)]
pub(super) struct OAuthHttpClient {
    pub(super) inner: ReqwestClient,
    pub(super) rate_limit_listener: Arc<Mutex<Option<RateLimitListener>>>,
    pub(super) rate_limit_cancel: Arc<AtomicBool>,
    /// Rewrite HTTPS requests to use HTTP instead.
    ///
    /// This is a workaround to bypass some checks that require an HTTPS URL,
    /// but we can only mock HTTP URLs.
    #[cfg(test)]
    pub(super) insecure_rewrite_https_to_http: bool,
}

impl std::fmt::Debug for OAuthHttpClient {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("OAuthHttpClient").finish_non_exhaustive()
    }
}

fn retry_after_ms(response: &HttpResponse) -> Option<u64> {
    if let Some(value) = response.headers().get(http::header::RETRY_AFTER) {
        if let Ok(seconds) = value.to_str().ok()?.trim().parse::<u64>() {
            return Some(seconds.saturating_mul(1000));
        }
    }
    let body: serde_json::Value = serde_json::from_slice(response.body()).ok()?;
    body.get("retry_after_ms")?.as_u64()
}

impl<'c> AsyncHttpClient<'c> for OAuthHttpClient {
    type Error = HttpClientError<reqwest::Error>;

    type Future = BoxFuture<'c, Result<HttpResponse, Self::Error>>;

    fn call(&'c self, request: HttpRequest) -> Self::Future {
        Box::pin(async move {
            #[cfg(test)]
            let request = if self.insecure_rewrite_https_to_http
                && request.uri().scheme().is_some_and(|scheme| *scheme == http::uri::Scheme::HTTPS)
            {
                let mut request = request;

                let mut uri_parts = request.uri().clone().into_parts();
                uri_parts.scheme = Some(http::uri::Scheme::HTTP);
                *request.uri_mut() = http::uri::Uri::from_parts(uri_parts)
                    .expect("reconstructing URI from parts should work");

                request
            } else {
                request
            };

            let listener = self
                .rate_limit_listener
                .lock()
                .ok()
                .and_then(|guard| guard.clone());
            let Some(listener) = listener else {
                return self.inner.call(request).await;
            };
            for attempt in 0..3 {
                let response = self.inner.call(request.clone()).await?;
                if response.status().as_u16() != 429 {
                    return Ok(response);
                }
                if attempt == 2 {
                    listener(RateLimitNotice::Exhausted);
                    return Ok(response);
                }
                let mut wait_ms = retry_after_ms(&response).unwrap_or(1000);
                listener(RateLimitNotice::Waiting(wait_ms));
                while wait_ms > 0 {
                    if self.rate_limit_cancel.load(Ordering::SeqCst) {
                        return Ok(response);
                    }
                    let slice = wait_ms.min(50);
                    matrix_sdk_common::sleep::sleep(Duration::from_millis(slice)).await;
                    wait_ms -= slice;
                }
                if self.rate_limit_cancel.load(Ordering::SeqCst) {
                    return Ok(response);
                }
            }
            unreachable!()
        })
    }
}

/// Check the status code of the given HTTP response to identify errors.
pub(super) fn check_http_response_status_code<T: ErrorResponse + 'static>(
    http_response: &HttpResponse,
) -> Result<(), RequestTokenError<HttpClientError<reqwest::Error>, T>> {
    if http_response.status().as_u16() < 400 {
        return Ok(());
    }

    let reason = http_response.body().as_slice();
    let error = if reason.is_empty() {
        RequestTokenError::Other("server returned an empty error response".to_owned())
    } else {
        match serde_json::from_slice(reason) {
            Ok(error) => RequestTokenError::ServerResponse(error),
            Err(error) => RequestTokenError::Other(error.to_string()),
        }
    };

    Err(error)
}

/// Check that the server returned a response with a JSON `Content-Type`.
pub(super) fn check_http_response_json_content_type<T: ErrorResponse + 'static>(
    http_response: &HttpResponse,
) -> Result<(), RequestTokenError<HttpClientError<reqwest::Error>, T>> {
    let Some(content_type) = http_response.headers().get(http::header::CONTENT_TYPE) else {
        return Ok(());
    };

    if content_type
        .to_str()
        // Check only the beginning of the content type, because there might be
        // extra parameters, like a charset.
        .is_ok_and(|ct| ct.to_lowercase().starts_with(mime::APPLICATION_JSON.essence_str()))
    {
        Ok(())
    } else {
        Err(RequestTokenError::Other(format!(
            "unexpected response Content-Type: {content_type:?}, should be `{}`",
            mime::APPLICATION_JSON
        )))
    }
}

#[cfg(test)]
mod tests {
    use std::assert_matches;

    use matrix_sdk_test::async_test;
    use oauth2::{RequestTokenError, basic::BasicErrorResponse};

    use super::{check_http_response_json_content_type, check_http_response_status_code};

    #[test]
    fn test_check_http_response_status_code() {
        // OK
        let response = http::Response::builder().status(200).body(Vec::<u8>::new()).unwrap();
        assert_matches!(check_http_response_status_code::<BasicErrorResponse>(&response), Ok(()));

        // Error without body.
        let response = http::Response::builder().status(404).body(Vec::<u8>::new()).unwrap();
        assert_matches!(
            check_http_response_status_code::<BasicErrorResponse>(&response),
            Err(RequestTokenError::Other(_))
        );

        // Error with invalid body.
        let response =
            http::Response::builder().status(404).body(b"invalid error format".to_vec()).unwrap();
        assert_matches!(
            check_http_response_status_code::<BasicErrorResponse>(&response),
            Err(RequestTokenError::Other(_))
        );

        // Error with valid body.
        let response = http::Response::builder()
            .status(404)
            .body(br#"{"error": "invalid_request"}"#.to_vec())
            .unwrap();
        assert_matches!(
            check_http_response_status_code::<BasicErrorResponse>(&response),
            Err(RequestTokenError::ServerResponse(_))
        );
    }

    #[test]
    fn test_check_http_response_json_content_type() {
        // Valid content type.
        let response = http::Response::builder()
            .status(200)
            .header(http::header::CONTENT_TYPE, "application/json")
            .body(b"{}".to_vec())
            .unwrap();
        assert_matches!(
            check_http_response_json_content_type::<BasicErrorResponse>(&response),
            Ok(())
        );

        // Valid content type with charset.
        let response = http::Response::builder()
            .status(200)
            .header(http::header::CONTENT_TYPE, "application/json; charset=utf-8")
            .body(b"{}".to_vec())
            .unwrap();
        assert_matches!(
            check_http_response_json_content_type::<BasicErrorResponse>(&response),
            Ok(())
        );

        // Without content type.
        let response = http::Response::builder().status(200).body(b"{}".to_vec()).unwrap();
        assert_matches!(
            check_http_response_json_content_type::<BasicErrorResponse>(&response),
            Ok(())
        );

        // Wrong content type.
        let response = http::Response::builder()
            .status(200)
            .header(http::header::CONTENT_TYPE, "text/html")
            .body(b"<html><body><h1>HTML!</h1></body></html>".to_vec())
            .unwrap();
        assert_matches!(
            check_http_response_json_content_type::<BasicErrorResponse>(&response),
            Err(RequestTokenError::Other(_))
        );
    }

    #[async_test]
    async fn a_429_is_reported_and_retried_when_a_listener_is_set() {
        use std::sync::{Arc, Mutex};

        use oauth2::AsyncHttpClient;
        use oauth2_reqwest::ReqwestClient;
        use wiremock::{Mock, MockServer, ResponseTemplate, matchers::{method, path}};

        use super::{OAuthHttpClient, RateLimitListener, RateLimitNotice};

        let server = MockServer::start().await;
        server
            .register(
                Mock::given(method("POST"))
                    .and(path("/token"))
                    .respond_with(
                        ResponseTemplate::new(429)
                            .insert_header("Retry-After", "1")
                            .set_body_json(serde_json::json!({ "error": "slow_down" })),
                    )
                    .up_to_n_times(1)
                    .expect(1),
            )
            .await;
        server
            .register(
                Mock::given(method("POST"))
                    .and(path("/token"))
                    .respond_with(
                        ResponseTemplate::new(200)
                            .set_body_json(serde_json::json!({ "access_token": "tok" })),
                    )
                    .expect(1),
            )
            .await;

        let waits = Arc::new(Mutex::new(Vec::new()));
        let seen = Arc::clone(&waits);
        let listener: RateLimitListener =
            Arc::new(move |notice| seen.lock().unwrap().push(notice));
        let client = OAuthHttpClient {
            inner: ReqwestClient::from(reqwest::Client::new()),
            rate_limit_listener: Arc::new(Mutex::new(Some(listener))),
            rate_limit_cancel: Arc::new(std::sync::atomic::AtomicBool::new(false)),
            insecure_rewrite_https_to_http: false,
        };
        let url = format!("{}/token", server.uri()).parse::<http::Uri>().unwrap();
        let request =
            http::Request::builder().method("POST").uri(url).body(Vec::new()).unwrap();
        let response = client.call(request).await.unwrap();
        assert_eq!(response.status().as_u16(), 200);
        assert_eq!(*waits.lock().unwrap(), vec![RateLimitNotice::Waiting(1000)]);
    }

    #[async_test]
    async fn a_cancelled_wait_returns_the_429_without_retrying() {
        use std::sync::{
            Arc, Mutex,
            atomic::{AtomicBool, Ordering},
        };
        use std::time::Duration;

        use oauth2::AsyncHttpClient;
        use oauth2_reqwest::ReqwestClient;
        use wiremock::{Mock, MockServer, ResponseTemplate, matchers::{method, path}};

        use super::{OAuthHttpClient, RateLimitListener, RateLimitNotice};

        let server = MockServer::start().await;
        server
            .register(
                Mock::given(method("POST"))
                    .and(path("/token"))
                    .respond_with(
                        ResponseTemplate::new(429)
                            .insert_header("Retry-After", "30")
                            .set_body_json(serde_json::json!({ "error": "slow_down" })),
                    )
                    .expect(1),
            )
            .await;

        let waits = Arc::new(Mutex::new(Vec::new()));
        let seen = Arc::clone(&waits);
        let listener: RateLimitListener =
            Arc::new(move |notice| seen.lock().unwrap().push(notice));
        let cancel = Arc::new(AtomicBool::new(false));
        let client = OAuthHttpClient {
            inner: ReqwestClient::from(reqwest::Client::new()),
            rate_limit_listener: Arc::new(Mutex::new(Some(listener))),
            rate_limit_cancel: Arc::clone(&cancel),
            insecure_rewrite_https_to_http: false,
        };
        let url = format!("{}/token", server.uri()).parse::<http::Uri>().unwrap();
        let request =
            http::Request::builder().method("POST").uri(url).body(Vec::new()).unwrap();
        let handle = tokio::spawn(async move { client.call(request).await });
        while waits.lock().unwrap().is_empty() {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
        cancel.store(true, Ordering::SeqCst);
        let response = handle.await.unwrap().unwrap();
        assert_eq!(response.status().as_u16(), 429);
        assert_eq!(*waits.lock().unwrap(), vec![RateLimitNotice::Waiting(30000)]);
    }
}
