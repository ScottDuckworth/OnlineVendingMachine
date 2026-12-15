/**
 * ntfy.sh push notification helper.
 */

export interface NotifyOptions {
  title?: string;
  priority?: "min" | "low" | "default" | "high" | "urgent";
  tags?: string[];
}

export async function sendNotification(
  topic: string | undefined,
  message: string,
  options: NotifyOptions = {},
  fetchImpl: typeof fetch = fetch
): Promise<boolean> {
  if (!topic || topic.trim().length === 0) {
    return false;
  }

  const headers: Record<string, string> = {
    "Content-Type": "text/plain; charset=utf-8",
  };
  if (options.title) {
    headers["Title"] = options.title;
  }
  if (options.priority) {
    headers["Priority"] = options.priority;
  }
  if (options.tags && options.tags.length > 0) {
    headers["Tags"] = options.tags.join(",");
  }

  try {
    const response = await fetchImpl(`https://ntfy.sh/${encodeURIComponent(topic.trim())}`, {
      method: "POST",
      headers,
      body: message,
    });
    return response.ok;
  } catch {
    return false;
  }
}
