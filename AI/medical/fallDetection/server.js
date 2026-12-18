const http = require("http");
const https = require("https");
const fs = require("fs");
const path = require("path");

const PORT = 5500;
const ROOT = __dirname;
const HTML_FILE = path.join(ROOT, "notification.html");

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "application/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".csv": "text/csv; charset=utf-8"
};

const server = http.createServer((req, res) => {
  const reqPath = (req.url || "/").split("?")[0];

  if (req.method === "POST" && reqPath === "/ntfy-proxy") {
    const urlObj = new URL(req.url, `http://127.0.0.1:${PORT}`);
    const topic = (urlObj.searchParams.get("topic") || "").replace(/[^A-Za-z0-9_-]/g, "");
    if (!topic) {
      res.writeHead(400, { "Content-Type": "text/plain; charset=utf-8" });
      res.end("Missing topic");
      return;
    }

    let body = "";
    req.on("data", chunk => (body += chunk));
    req.on("end", () => {
      const upstream = https.request(
        `https://ntfy.sh/${encodeURIComponent(topic)}`,
        {
          method: "POST",
          headers: {
            "Content-Type": "text/plain; charset=utf-8",
            "Content-Length": Buffer.byteLength(body)
          }
        },
        upRes => {
          res.writeHead(upRes.statusCode || 502, {
            "Content-Type": upRes.headers["content-type"] || "text/plain; charset=utf-8"
          });
          upRes.pipe(res);
        }
      );
      upstream.on("error", err => {
        res.writeHead(502, { "Content-Type": "text/plain; charset=utf-8" });
        res.end("Upstream error: " + err.message);
      });
      upstream.write(body);
      upstream.end();
    });
    return;
  }

  const filePath = reqPath === "/" ? HTML_FILE : path.join(ROOT, path.normalize(reqPath));
  if (!filePath.startsWith(ROOT)) {
    res.writeHead(403);
    res.end("Forbidden");
    return;
  }

  fs.readFile(filePath, (err, data) => {
    if (err) {
      res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8" });
      res.end("Not found");
      return;
    }
    const ext = path.extname(filePath).toLowerCase();
    res.writeHead(200, { "Content-Type": MIME[ext] || "application/octet-stream" });
    res.end(data);
  });
});

server.listen(PORT, "127.0.0.1", () => {
  console.log(`Server running at http://localhost:${PORT}`);
});
